/* The node load into an empty graph over the real store and transaction manager: ids in key order from 0, the labels,
 * the properties (including the key), the statistics, a duplicate key that leaves the graph empty, a 100,000-row load
 * that spills every sorter, and a 5,000-byte value stored as a large value. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "exec.h"
#include "io.h"
#include "ld.h"
#include "ld_internal.h"
#include "store.h"
#include "store_internal.h"
#include "txn_test.h"

enum : uint64_t { G_FIRST = 200, ROWS_BIG = 100000, ROWS_RELS = 500000, NAME_LONG = 5000, CAPPED_SLABS = 24 };

static struct txn_test ld_test;
/* Whether the last load that succeeded resolved its relationship ends through the key map. */
static bool keymap_last;
static bool direct_build_last, ordered_last;
static uint64_t position_runs_last;
static uint64_t ex_read_last; /* the existing nodes whose key the last load that succeeded read */
static uint64_t ex_rows_last; /* the rows it walked to find them */
static bool rank_map_last;
static uint8_t phase_last; /* the phase the last run_load's job stopped in */
static char csv_big[ROWS_BIG * 32];
static char csv_long[NAME_LONG + 64];

/* An io_source over a byte buffer, read in short pieces so that every refill runs. */
struct memory_source {
    const uint8_t *bytes;
    uint64_t len;
    uint64_t pos;
};

static cn_status memory_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct memory_source *src = ctx;
    *n = 0;
    if (src->pos >= src->len) return CN_EOF;
    const uint32_t give = cap < 3000 ? cap : 3000;
    *n = src->len - src->pos < give ? (uint32_t)(src->len - src->pos) : give;
    memcpy(dst, src->bytes + src->pos, *n);
    src->pos += *n;
    return CN_OK;
}

static cn_status memory_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct memory_source *src = ctx;
    *n = 0;
    if (off >= src->len) return CN_EOF;
    const uint32_t give = cap < 3000 ? cap : 3000;
    *n = src->len - off < give ? (uint32_t)(src->len - off) : give;
    memcpy(dst, src->bytes + off, *n);
    return CN_OK;
}

static cn_status memory_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct memory_source *)ctx)->len;
    return CN_OK;
}

/* The spec of one load: a CSV node source with columns id (key, stored), name and age, label Person, and key label
 * Person. */
struct load_spec {
    struct memory_source memory;
    struct io_source input;
    struct io_options options;
    cn_slice label;
    cn_slice key_label;
    cn_slice names[1];
    cn_slice columns[3];
    bool has_rels;
    struct memory_source rel_memory;
    struct io_source rel_input;
    struct io_options rel_options;
};

static cn_status label_name(void *ctx, uint64_t index, cn_slice *out)
{
    struct load_spec *spec = ctx;
    if (index != 0) return CN_ERR_ARGUMENT;
    *out = spec->label;
    return CN_OK;
}

/* The column count of the node source: 3 (id, name, age) unless a test widens it. Column 0 is the key. */
static uint32_t node_columns = 3;

static cn_status column_role(void *ctx, uint64_t index, struct ld_column *out)
{
    (void)ctx;
    if (index >= node_columns) return CN_ERR_ARGUMENT;
    *out = (struct ld_column){.role = index == 0 ? LD_COL_KEY : LD_COL_PROPERTY};
    return CN_OK;
}

/* The column count of the relationship source: 3 (src, dst, since) unless a test widens it. */
static uint32_t rel_columns = 3;

static cn_status rel_column_role(void *ctx, uint64_t index, struct ld_column *out)
{
    (void)ctx;
    if (index >= rel_columns) return CN_ERR_ARGUMENT;
    const uint8_t role = index == 0 ? LD_COL_SRC_KEY : index == 1 ? LD_COL_DST_KEY : LD_COL_PROPERTY;
    *out = (struct ld_column){.role = role};
    return CN_OK;
}

static cn_status source_of(void *ctx, uint32_t index, struct ld_source *out)
{
    struct load_spec *spec = ctx;
    if (index == 1 && spec->has_rels) {
        *out = (struct ld_source){.input = &spec->rel_input,
                                  .options = &spec->rel_options,
                                  .labels = {.n = 0},
                                  .key_label = spec->key_label,
                                  .src_label = spec->key_label,
                                  .dst_label = spec->key_label,
                                  .type = {(const uint8_t *)"KNOWS", 5},
                                  .n_columns = rel_columns,
                                  .column = rel_column_role,
                                  .kind = LD_RELS,
                                  .format = IO_FMT_CSV};
        return CN_OK;
    }
    if (index != 0) return CN_ERR_ARGUMENT;
    *out = (struct ld_source){.input = &spec->input,
                              .options = &spec->options,
                              .labels = {.n = 1, .get = label_name, .ctx = spec},
                              .key_label = spec->key_label,
                              .n_columns = node_columns,
                              .column = column_role,
                              .kind = LD_NODES,
                              .format = IO_FMT_CSV};
    return CN_OK;
}

static void spec_init(struct load_spec *spec, const char *text, uint64_t len)
{
    spec->memory = (struct memory_source){.bytes = (const uint8_t *)text, .len = len};
    spec->input = (struct io_source){
        .read = memory_read, .read_at = memory_read_at, .size = memory_size, .ctx = &spec->memory, .ordinal = 0};
    spec->options = (struct io_options){.header = true, .delimiter = ',', .quote = '"'};
    spec->label = (cn_slice){(const uint8_t *)"Person", 6};
    spec->key_label = spec->label;
    spec->has_rels = false;
}

static void rel_spec_init(struct load_spec *spec, const char *text, uint64_t len)
{
    spec->rel_memory = (struct memory_source){.bytes = (const uint8_t *)text, .len = len};
    spec->rel_input = (struct io_source){
        .read = memory_read, .read_at = memory_read_at, .size = memory_size, .ctx = &spec->rel_memory, .ordinal = 1};
    spec->rel_options = (struct io_options){.header = true, .delimiter = ',', .quote = '"'};
    spec->has_rels = true;
}

static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

static cn_status test_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return txn_test_publish((struct txn_test *)(void *)ckpt, txn);
}

/* Installs the trees of a publish as the checkpoint commit does: their KS_TREEDIR rows, then the owner. */
static bool install_published(struct txn *txn)
{
    uint64_t owner = 0, n = 0;
    txn_tree_fn *tree = nullptr;
    void *ctx = nullptr;
    txn_publish_get(txn, &owner, &n, &tree, &ctx);
    if (owner == 0 || n == 0) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint16_t tag = 0;
        uint64_t graph = 0, index = 0;
        struct fmt_tree_ref ref;
        if (tree(ctx, i, &tag, &graph, &index, &ref) != CN_OK) return false;
        struct store_key key;
        store_key_treedir(&key, tag, graph, index);
        uint8_t val[64];
        base_wcursor out = {val, val + sizeof val};
        if (!fmt_tree_ref_encode(&ref, &out) ||
            bt_test_put(&ld_test.b, &ld_test.b.meta.tree, store_key_slice(&key), (cn_slice){val, (size_t)(out.p - val)},
                        BT_PUT_UPSERT) != CN_OK)
            return false;
    }
    return bt_test_publish_owner(&ld_test.b, owner) == CN_OK;
}

/* When set, run_load calls it after its transaction began and before its job opens. */
static void (*step_hook)(void);
static bool deny_growth;

/* Runs the load of job_spec in a transaction of its own, which is committed on success. Gives the status of the load
 * and its result. */
static cn_status run_load(struct ld_spec *job_spec, uint64_t instance_seq_node, mem_account account,
                          struct ld_result *result)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    CN_TRY(txn_begin(ld_test.mgr, 0, nullptr, 1, &txn));
    cn_status status = txn_stmt_begin(txn, true, &stmt_no);
    struct exec_ctx exec = {.run = ld_test.b.ctx, .txn = txn};
    exec.run.account = account;
    if (status == CN_OK) status = exec_lobs_open(&exec.lobs, &exec.run);
    ld_test.seq_next[FMT_SEQ_NODE] = instance_seq_node;
    ld_test.seq_next[FMT_SEQ_REL_ID] = 0;
    struct ld_env env = {.exec = &exec};
    static struct ld_job job;
    if (status == CN_OK && step_hook != nullptr) step_hook();
    // Admission changes the free grant. Take the remainder only once the transaction has started.
    mem_account hog = 0;
    if (status == CN_OK && deny_growth) {
        status = mem_account_open(exec.run.runtime, 0, UINT32_MAX, &hog);
        deny_growth = false;
    }
    if (status == CN_OK) status = ld_job_open(&job, &env, job_spec);
    bool done = false;
    while (status == CN_OK && !done) {
        status = ld_bulk_step(&job, &done);
        if (status == CN_WAIT) {
            spin(ld_job_wait(&job));
            status = CN_OK;
        }
    }
    phase_last = ((const struct ld_state *)(const void *)job.state)->phase;
    if (status == CN_OK) {
        ld_job_result(&job, result);
        const struct ld_state *state = (const struct ld_state *)(const void *)job.state;
        keymap_last = state->keymap_used;
        position_runs_last = pc_array_size(&state->positions.arr);
        ex_read_last = state->ex_read;
        ex_rows_last = state->ex_rows;
        rank_map_last = state->keymap_used && !state->stream_open[LD_S_KEYS];
        ordered_last = state->keymap_used && state->out_ordered;
        direct_build_last = !state->stream_open[LD_S_IN_SORTED] && !state->stream_open[LD_S_RTYPE_SORTED] &&
                            !state->stream_open[LD_S_PROPS_SORTED] && !state->stream_open[LD_S_EPROPS_SORTED] &&
                            !state->stream_open[LD_S_LABELS_SORTED] && !state->sorter_open;
    }
    ld_job_close(&job);
    if (hog) mem_account_close(exec.run.runtime, hog);
    if (exec.lobs != nullptr) exec_lobs_close(exec.lobs);
    if (status == CN_OK && result->path == LD_PATH_FAST && result->rows_read != 0 && !install_published(txn))
        status = CN_ERR_INTERNAL;
    status = txn_stmt_end(txn, status);
    if (status == CN_OK)
        status = txn_test_commit(&ld_test, txn);
    else
        txn_rollback(txn);
    return status;
}

/* Runs one load of text, and of rel_text when it is not null, into the graph named name. */
static cn_status load_full(const char *text, uint64_t len, const char *rel_text, uint64_t rel_len, const char *name,
                           uint64_t instance_seq_node, mem_account account, struct ld_result *result)
{
    static struct load_spec spec;
    spec_init(&spec, text, len);
    if (rel_text != nullptr) rel_spec_init(&spec, rel_text, rel_len);
    const cn_slice graph = {(const uint8_t *)name, strlen(name)};
    struct ld_spec job_spec = {.graph = graph, .n_sources = spec.has_rels ? 2u : 1u, .source = source_of, .ctx = &spec};
    return run_load(&job_spec, instance_seq_node, account, result);
}

static cn_status load_text(const char *text, uint64_t len, const char *name, uint64_t instance_seq_node,
                           mem_account account, struct ld_result *result)
{
    return load_full(text, len, nullptr, 0, name, instance_seq_node, account, result);
}

static cn_status read_begin(struct txn **out)
{
    return txn_begin(ld_test.mgr, 0, nullptr, 1, out);
}

/* The property value of one node, decoded, or false when absent. */
struct prop_read {
    uint64_t want;
    bool found, lob;
    cn_slice value;
    uint8_t *bytes; /* the value is copied here: store lends it for the callback only */
};
static uint8_t prop_bytes[8192];

static cn_status prop_cb(void *ctx, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct prop_read *read = ctx;
    if (prop == read->want) {
        read->found = true;
        read->lob = is_lob;
        if (value_enc.len > sizeof prop_bytes) return CN_ERR_ARGUMENT;
        memcpy(read->bytes, value_enc.ptr, value_enc.len);
        read->value = (cn_slice){read->bytes, value_enc.len};
    }
    return CN_OK;
}

static bool node_prop(struct txn *txn, uint64_t graph, uint64_t node, uint64_t prop, struct prop_read *out)
{
    *out = (struct prop_read){.want = prop, .bytes = prop_bytes};
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = graph, .node = node};
    const cn_status dbg = store_element_props(txn, &owner, prop_cb, out);
    return dbg == CN_OK && out->found;
}

static bool decode_int(cn_slice enc, int64_t *out)
{
    base_cursor cur = {enc.ptr, enc.ptr + enc.len};
    val_ref value;
    const bool dec = val_decode(&cur, &value);
    return dec && value.tag == FMT_TAG_INTEGER && (*out = value.u.i, true);
}

static bool name_is(cn_slice enc, const char *text)
{
    base_cursor cur = {enc.ptr, enc.ptr + enc.len};
    val_ref value;
    return val_decode(&cur, &value) && value.tag == FMT_TAG_STRING && value.u.s.len == strlen(text) &&
           memcmp(value.u.s.ptr, text, value.u.s.len) == 0;
}

static uint64_t prop_id(struct txn *txn, const char *name)
{
    bool found = false;
    uint64_t id = 0;
    const struct base_src src = base_src_slice(&(const cn_slice){(const uint8_t *)name, strlen(name)});
    return store_name_find(txn, FMT_NAME_PROPERTY, &src, &found, &id) == CN_OK && found ? id : 0;
}

static uint64_t label_id(struct txn *txn, const char *name)
{
    bool found = false;
    uint64_t id = 0;
    const struct base_src src = base_src_slice(&(const cn_slice){(const uint8_t *)name, strlen(name)});
    return store_name_find(txn, FMT_NAME_LABEL, &src, &found, &id) == CN_OK && found ? id : 0;
}

static int64_t stat_of(struct txn *txn, uint64_t graph, uint8_t stat, uint64_t a, uint64_t b)
{
    int64_t value = -1;
    const uint64_t subject[3] = {a, b, 0};
    return store_stat_read(txn, graph, stat, subject, &value) == CN_OK ? value : -1;
}

static uint64_t graph_of(struct txn *txn, const char *name, bool *found)
{
    uint64_t graph = 0;
    const struct base_src src = base_src_slice(&(const cn_slice){(const uint8_t *)name, strlen(name)});
    *found = store_graph_resolve(txn, &src, &graph) == CN_OK;
    return graph;
}

/* The persons of the small load: ids follow the key order from 0, and each node carries its labels and properties. */
static void small_body(void *, uint32_t, int *failed)
{
    static const char text[] = "id,name,age\n1,Ann,34\n2,Bob,41\n";
    struct ld_result result = {0};
    CN_CHECK(load_text(text, sizeof text - 1, "g", 0, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.rows_read == 2 && result.nodes_loaded == 2 && result.path == LD_PATH_FAST);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found);
    const uint64_t label = label_id(txn, "Person"), id_prop = prop_id(txn, "id"), name_prop = prop_id(txn, "name"),
                   age_prop = prop_id(txn, "age");
    CN_CHECK(label != 0 && id_prop != 0 && name_prop != 0 && age_prop != 0);
    CN_CHECK(id_prop < name_prop && name_prop < age_prop);

    // Node 0 is key 1 (Ann) and node 1 is key 2 (Bob): ids from 0 in key order.
    struct prop_read read;
    int64_t value = 0;

    CN_CHECK(node_prop(txn, graph, 0, id_prop, &read) && decode_int(read.value, &value) && value == 1);
    CN_CHECK(node_prop(txn, graph, 0, name_prop, &read) && name_is(read.value, "Ann"));
    CN_CHECK(node_prop(txn, graph, 0, age_prop, &read) && decode_int(read.value, &value) && value == 34);
    CN_CHECK(node_prop(txn, graph, 1, id_prop, &read) && decode_int(read.value, &value) && value == 2);
    CN_CHECK(node_prop(txn, graph, 1, name_prop, &read) && name_is(read.value, "Bob"));
    CN_CHECK(!node_prop(txn, graph, 2, id_prop, &read));

    // The label of each node, and the counts of nodes: in all, per label and per property.
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 2);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, label, 0) == 2);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, name_prop, 1) == 2);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, id_prop, 1) == 2);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, age_prop, 1) == 2);
    txn_rollback(txn);

    // A duplicate key fails the load, and the graph stays as it was: a new name has no graph.
    static const char dup[] = "id,name,age\n5,Cy,20\n5,Di,21\n";
    CN_CHECK(load_text(dup, sizeof dup - 1, "h", 0, ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(read_begin(&txn) == CN_OK);
    graph_of(txn, "h", &found);
    CN_CHECK(!found);
    txn_rollback(txn);
}

static void big_body(void *, uint32_t, int *failed)
{
    size_t len = 0;
    len += (size_t)snprintf(csv_big, sizeof csv_big, "id,name,age\n");
    for (uint32_t i = 1; i <= ROWS_BIG; i++)
        len += (size_t)snprintf(csv_big + len, sizeof csv_big - len, "%u,n%u,%u\n", i, i, i % 90);
    // The account of the load is capped, so the sorters of its 100,000 rows must spill.
    mem_account capped = 0;
    CN_CHECK(mem_account_open(ld_test.b.s.base.runtime, CAPPED_SLABS, CAPPED_SLABS, &capped) == CN_OK);
    struct ld_result result = {0};
    CN_CHECK(load_text(csv_big, len, "big", 0, capped, &result) == CN_OK);
    mem_account_close(ld_test.b.s.base.runtime, capped);
    CN_CHECK(result.nodes_loaded == ROWS_BIG);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "big", &found);
    CN_CHECK(found);
    const uint64_t name_prop = prop_id(txn, "name"), id_prop = prop_id(txn, "id");
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == ROWS_BIG);
    struct prop_read read;
    int64_t value = 0;
    // Sampled: first, middle and last, by keys.
    const uint32_t sample[3] = {0, ROWS_BIG / 2, ROWS_BIG - 1};
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(node_prop(txn, graph, sample[i], id_prop, &read) && decode_int(read.value, &value) &&
                 value == (int64_t)sample[i] + 1);
        char want[16];
        snprintf(want, sizeof want, "n%u", sample[i] + 1);
        CN_CHECK(node_prop(txn, graph, sample[i], name_prop, &read) && name_is(read.value, want));
    }
    txn_rollback(txn);
}

static void long_body(void *, uint32_t, int *failed)
{
    size_t len = (size_t)snprintf(csv_long, sizeof csv_long, "id,name,age\n7,");
    memset(csv_long + len, 'x', NAME_LONG);
    len += NAME_LONG;
    len += (size_t)snprintf(csv_long + len, sizeof csv_long - len, ",9\n");
    struct ld_result result = {0};
    CN_CHECK(load_text(csv_long, len, "long", 0, ld_test.b.ctx.account, &result) == CN_OK);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "long", &found);
    CN_CHECK(found);
    const uint64_t name_prop = prop_id(txn, "name");
    struct prop_read read;
    CN_CHECK(node_prop(txn, graph, 0, name_prop, &read) && read.lob);
    lob_loc loc;
    CN_CHECK(store_row_lob(txn, read.value, &loc) == CN_OK);
    val_ref body = {.tag = FMT_TAG_LOB_REF};
    memcpy(body.u.raw, &loc, sizeof loc);
    struct val_reader reader;
    uint64_t total = 0;
    CN_CHECK(val_reader_open(&reader, &body, &ld_test.b.ctx) == CN_OK);
    for (;;) {
        uint8_t piece[512];
        uint32_t got = 0;
        const cn_status status = val_reader_read(&reader, piece, sizeof piece, &got);
        for (uint32_t i = 0; i < got; i++) CN_CHECK(piece[i] == 'x');
        total += got;
        if (status == CN_EOF) break;
        CN_CHECK(status == CN_OK);
    }
    CN_CHECK(total == NAME_LONG);
    txn_rollback(txn);
}

static void run_fixture(int *failed, void (*body)(void *, uint32_t, int *))
{
    struct txn_test *test = &ld_test;
    CN_CHECK(txn_test_start_n(test, 2, 0) == CN_OK);
    static const _Atomic(uint32_t) no_cancel;
    test->b.ctx.cancel = &no_cancel;
    struct store *store = nullptr;
    const uint8_t key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->b.s.base.runtime, test->mgr, key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->env.store = store;
    test->env.commit = test_commit;
    test->env.stmt_clear = store_stmt_clear;
    test->seq_next[FMT_SEQ_CATALOG] = G_FIRST;
    test->seq_next[FMT_SEQ_NODE] = 0;
    const bool passed = buf_test_run(&test->b.s.base, 1, body, nullptr);
    store_close(store);
    txn_test_stop(test);
    CN_CHECK(passed);
}

static char csv_rels[ROWS_RELS * 28];

static void put_be(uint8_t *at, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++) at[i] = (uint8_t)(value >> (56 - 8 * i));
}

/* The relationship rows of the example: the rows of one source, keyed by its node ids. */
static uint64_t count_rows(struct txn *txn, uint16_t keyspace, uint64_t graph, uint8_t *first, uint32_t first_cap,
                           uint32_t *first_len)
{
    uint8_t lo[10] = {0}, hi[42];
    memset(hi, 0xFF, sizeof hi);
    lo[0] = (uint8_t)(keyspace >> 8);
    lo[1] = (uint8_t)keyspace;
    for (uint32_t i = 0; i < 8; i++) {
        lo[2 + i] = (uint8_t)(graph >> (56 - 8 * i));
        hi[2 + i] = (uint8_t)(graph >> (56 - 8 * i));
    }
    hi[0] = lo[0];
    hi[1] = lo[1];
    static struct store_iter iter;
    uint64_t total = 0;
    *first_len = 0;
    const cn_status opened = store_iter_open(&iter, txn, &ld_test.b.ctx, keyspace, graph, 0, (cn_slice){lo, sizeof lo},
                                             (cn_slice){hi, sizeof hi}, nullptr);
    if (opened != CN_OK) {
        return UINT64_MAX;
    }
    const struct store_rows *rows = nullptr;
    cn_status status;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK) {
        for (uint32_t i = 0; i < rows->n; i++) {
            if (total == 0 && first_cap >= rows->row[i].key.len) {
                memcpy(first, rows->row[i].key.ptr, rows->row[i].key.len);
                *first_len = (uint32_t)rows->row[i].key.len;
            }
            total++;
        }
    }
    store_iter_close(&iter);
    return status == CN_EOF ? total : UINT64_MAX;
}

static uint64_t rel_type_id(struct txn *txn)
{
    bool found = false;
    uint64_t id = 0;
    const struct base_src src = base_src_slice(&(const cn_slice){(const uint8_t *)"KNOWS", 5});
    return store_name_find(txn, FMT_NAME_RTYPE, &src, &found, &id) == CN_OK && found ? id : 0;
}

static bool rel_prop(struct txn *txn, uint64_t graph, uint64_t src, uint64_t type, uint64_t dst, uint64_t rel,
                     uint64_t prop, struct prop_read *out)
{
    *out = (struct prop_read){.want = prop, .bytes = prop_bytes};
    const struct store_owner owner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = graph, .node = src, .type = type, .dst = dst, .rel_id = rel};
    return store_element_props(txn, &owner, prop_cb, out) == CN_OK && out->found;
}

/* The example: two persons and one KNOWS relationship between them, both directions, the property and the statistics. A
 * target that is not a node fails the load with nothing visible. */
static void rels_body(void *, uint32_t, int *failed)
{
    static const char persons[] = "id,name,age\n1,Ann,34\n2,Bob,41\n";
    static const char knows[] = "src,dst,since\n1,2,2019\n";
    struct ld_result result = {0};
    CN_CHECK(load_full(persons, sizeof persons - 1, knows, sizeof knows - 1, "g", 0, ld_test.b.ctx.account, &result) ==
             CN_OK);
    CN_CHECK(result.nodes_loaded == 2 && result.rels_loaded == 1);
    CN_CHECK(ordered_last);
    CN_CHECK(position_runs_last == 2);
    CN_CHECK(rank_map_last);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found);
    const uint64_t type = rel_type_id(txn), since = prop_id(txn, "since");
    CN_CHECK(type != 0 && since != 0);
    // The one relationship, from node 0 (Ann) to node 1 (Bob), id 0, in each direction.
    uint8_t key[64];
    uint32_t key_len = 0;
    const uint64_t out_rows = count_rows(txn, FMT_KS_OUT, graph, key, sizeof key, &key_len);
    CN_CHECK(out_rows == 1 && key_len == 42);
    uint8_t want_out[32] = {0};
    put_be(want_out + 0, 0);
    put_be(want_out + 8, type);
    put_be(want_out + 16, 1);
    put_be(want_out + 24, 0);
    CN_CHECK(memcmp(key + 10, want_out, 32) == 0);
    CN_CHECK(count_rows(txn, FMT_KS_IN, graph, key, sizeof key, &key_len) == 1 && key_len == 42);
    uint8_t want_in[32] = {0};
    put_be(want_in + 0, 1);
    put_be(want_in + 8, type);
    put_be(want_in + 16, 0);
    put_be(want_in + 24, 0);
    CN_CHECK(memcmp(key + 10, want_in, 32) == 0);
    CN_CHECK(count_rows(txn, FMT_KS_RTYPE, graph, key, sizeof key, &key_len) == 1 && key_len == 34);
    uint8_t want_rt[24] = {0};
    put_be(want_rt + 0, type);
    put_be(want_rt + 8, 0);
    put_be(want_rt + 16, 0);
    CN_CHECK(memcmp(key + 10, want_rt, 24) == 0);
    struct prop_read read;
    int64_t value = 0;
    CN_CHECK(rel_prop(txn, graph, 0, type, 1, 0, since, &read) && decode_int(read.value, &value) && value == 2019);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, 0, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, type, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, since, 2) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 2);
    txn_rollback(txn);

    // Equal ends keep the input order, including a gap between two identical property sets.
    static const char ties[] = "src,dst,since\n2,1,1990\n1,2,2019\n1,2,\n1,2,2021\n";
    CN_CHECK(load_full(persons, sizeof persons - 1, ties, sizeof ties - 1, "ties", 0, ld_test.b.ctx.account, &result) ==
                 CN_OK &&
             result.rels_loaded == 4 && !ordered_last);
    CN_CHECK(read_begin(&txn) == CN_OK);
    const uint64_t tied = graph_of(txn, "ties", &found);
    CN_CHECK(found && count_rows(txn, FMT_KS_IN, tied, key, sizeof key, &key_len) == 4);
    CN_CHECK(count_rows(txn, FMT_KS_RTYPE, tied, key, sizeof key, &key_len) == 4);
    CN_CHECK(rel_prop(txn, tied, 0, type, 1, 0, since, &read) && decode_int(read.value, &value) && value == 2019);
    CN_CHECK(!rel_prop(txn, tied, 0, type, 1, 1, since, &read));
    bool last = rel_prop(txn, tied, 0, type, 1, 2, since, &read) && decode_int(read.value, &value) && value == 2021;
    txn_rollback(txn);
    CN_CHECK(last);

    // A target that is not a node fails the load, and the graph does not appear.
    static const char sparse[] = "id,name,age\n1,Ann,34\n133,Bob,41\n";
    static const char valid[] = "src,dst,since\n133,1,2020\n";
    CN_CHECK(load_full(sparse, sizeof sparse - 1, valid, sizeof valid - 1, "s", 0, ld_test.b.ctx.account, &result) ==
                 CN_OK &&
             result.rels_loaded == 1 && rank_map_last);
    static const char missing[] = "src,dst,since\n1,9,2020\n";
    CN_CHECK(load_full(sparse, sizeof sparse - 1, missing, sizeof missing - 1, "gap", 0, ld_test.b.ctx.account,
                       &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(load_full(persons, sizeof persons - 1, missing, sizeof missing - 1, "h", 0, ld_test.b.ctx.account,
                       &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(read_begin(&txn) == CN_OK);
    graph_of(txn, "h", &found);
    CN_CHECK(!found);
    txn_rollback(txn);
}

/* 100,000 nodes and 500,000 relationships on a capped account, so the sorters of the relationship passes spill. The
 * counts and the reverse, type and property records all come back complete. */
static void rels_big_body(void *, uint32_t, int *failed)
{
    size_t len = (size_t)snprintf(csv_big, sizeof csv_big, "id,name,age\n");
    for (uint32_t i = 1; i <= ROWS_BIG; i++)
        len += (size_t)snprintf(csv_big + len, sizeof csv_big - len, "%u,n%u,%u\n", i, i, i % 90);
    size_t rlen = (size_t)snprintf(csv_rels, sizeof csv_rels, "src,dst,since\n");
    for (uint32_t i = 0; i < ROWS_RELS; i++) {
        const uint32_t src = (i * 31) % ROWS_BIG + 1, dst = (i * 17 + 5) % ROWS_BIG + 1;
        rlen += (size_t)snprintf(csv_rels + rlen, sizeof csv_rels - rlen, "%u,%u,%u\n", src, dst, 2000 + i % 20);
    }
    mem_account capped = 0;
    CN_CHECK(mem_account_open(ld_test.b.s.base.runtime, CAPPED_SLABS, CAPPED_SLABS, &capped) == CN_OK);
    struct ld_result result = {0};
    const cn_status status = load_full(csv_big, len, csv_rels, rlen, "big", 0, capped, &result);
    mem_account_close(ld_test.b.s.base.runtime, capped);
    CN_CHECK(status == CN_OK);
    CN_CHECK(result.nodes_loaded == ROWS_BIG && result.rels_loaded == ROWS_RELS);
    CN_CHECK(direct_build_last);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "big", &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, 0, 0) == ROWS_RELS);
    uint32_t key_len = 0;
    CN_CHECK(count_rows(txn, FMT_KS_OUT, graph, nullptr, 0, &key_len) == ROWS_RELS);
    CN_CHECK(count_rows(txn, FMT_KS_IN, graph, nullptr, 0, &key_len) == ROWS_RELS);
    CN_CHECK(count_rows(txn, FMT_KS_RTYPE, graph, nullptr, 0, &key_len) == ROWS_RELS);
    txn_rollback(txn);
}

CN_TEST(u_ld_nodes_csv)
{
    run_fixture(failed, small_body);
    run_fixture(failed, big_body);
    run_fixture(failed, long_body);
}

CN_TEST(u_ld_rels_csv)
{
    run_fixture(failed, rels_body);
}

static void sort_grant_body(void *, uint32_t, int *failed)
{
    static struct ld_state state;
    struct exec_ctx exec = {.run = ld_test.b.ctx};
    state.exec = &exec;
    mem_runtime *runtime = exec.run.runtime;
    CN_CHECK(mem_account_open(runtime, CAPPED_SLABS, CAPPED_SLABS, &exec.run.account) == CN_OK);
    CN_CHECK(ld_sort_open(&state, 32) == CN_OK);
    const uint32_t grant = mem_grant_of(runtime, exec.run.account);
    ld_sort_close(&state);
    CN_CHECK(ld_key_sort_open(&state) == CN_OK);
    state.rank_map = true;
    struct ld_keylabel label = {.arity = 1};
    CN_CHECK(ld_vec_open(&state, &state.keylabels, sizeof label) == CN_OK);
    CN_CHECK(ld_vec_put(&state.keylabels, 0, &label) == CN_OK);
    CN_CHECK(ld_rank_add(&state, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1}) == CN_OK && state.rank_map);
    static const uint8_t payload[32768];
    for (uint32_t i = 0; i < 16; i++) CN_CHECK(ld_sort_add(&state, payload, 16, i, payload, sizeof payload) == CN_OK);
    ld_sort_close(&state);
    CN_CHECK(pc_array_park(&state.keylabels.arr) == CN_OK && pc_array_park(&state.keymap.arr) == CN_OK);
    CN_CHECK(mem_grant_of(runtime, exec.run.account) == CAPPED_SLABS + 1);
    ld_keymap_release(&state);
    ld_vec_close(&state.keylabels);
    const uint32_t left = mem_grant_of(runtime, exec.run.account);
    mem_account_close(runtime, exec.run.account);
    CN_CHECK(grant > CAPPED_SLABS && left == CAPPED_SLABS);
}

/* When the grant cannot grow, a staged stream prefix gives its slabs to the rank map, and the stream reads back in
 * order. */
static void rank_unstage_body(void *, uint32_t, int *failed)
{
    static struct ld_state state;
    static uint8_t row[1000], back[1000];
    struct exec_ctx exec = {.run = ld_test.b.ctx};
    state.exec = &exec;
    mem_runtime *runtime = exec.run.runtime;
    const uint32_t grant = mem_grant_of(runtime, exec.run.account);
    // The spilled stream's tail, and the copy's tail and reader.
    CN_CHECK(mem_grant_grow(runtime, exec.run.account, 3));
    struct ld_keylabel label = {.arity = 1};
    const mem_slab none = {nullptr};
    CN_CHECK(ld_vec_open(&state, &state.keylabels, sizeof label) == CN_OK);
    CN_CHECK(ld_vec_put(&state.keylabels, 0, &label) == CN_OK);
    CN_CHECK(ld_vec_open(&state, &state.keymap, sizeof none) == CN_OK);
    CN_CHECK(ld_vec_put(&state.keymap, 0, &none) == CN_OK);
    CN_CHECK(ld_stream_open(&state, LD_S_PROPS) == CN_OK);
    mem_account hog;
    CN_CHECK(mem_account_open(runtime, 0, 0, &hog) == CN_OK);
    for (uint32_t n = 1u << 20; n; n /= 2)
        while (mem_grant_grow(runtime, hog, n)) {
        }
    CN_CHECK(mem_grant_shrink(runtime, hog, 3) == 3);
    uint32_t rows = 0;
    for (; !state.streams[LD_S_PROPS].length || rows % 100; rows++) {
        memset(row, (int)rows, sizeof row);
        CN_CHECK(ld_stream_put(&state, LD_S_PROPS, row, sizeof row) == CN_OK);
    }
    CN_CHECK(state.staged[0] && !mem_grant_grow(runtime, exec.run.account, 1));
    state.rank_map = true;
    const int64_t keys = 2 * (MEM_SLAB_BYTES / 16) * 64 + 5;
    for (int64_t key = 0; key < keys; key++)
        CN_CHECK(ld_rank_add(&state, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = key}) == CN_OK);
    CN_CHECK(state.rank_map && state.km_slabs == 3 && !state.staged[0]);
    CN_CHECK(ld_stream_seal(&state, LD_S_PROPS) == CN_OK && ld_reader_open(&state, 0, LD_S_PROPS) == CN_OK);
    for (uint32_t i = 0; i < rows; i++) {
        memset(row, (int)i, sizeof row);
        CN_CHECK(ld_read(&state, 0, back, sizeof back) == CN_OK && memcmp(back, row, sizeof row) == 0);
    }
    CN_CHECK(ld_read(&state, 0, back, 1) == CN_EOF);
    ld_reader_close(&state, 0);
    ld_stream_drop(&state, LD_S_PROPS);
    ld_keymap_release(&state);
    ld_vec_close(&state.keylabels);
    mem_account_close(runtime, hog);
    CN_CHECK(mem_grant_shrink(runtime, exec.run.account, 3) == 3 && mem_grant_of(runtime, exec.run.account) == grant);
}

/* A reader of a sealed stream in temp reads ahead in slabs the grant grows by, and gives them back at its close. */
static void reader_ahead_body(void *, uint32_t, int *failed)
{
    static struct ld_state state;
    static uint8_t bytes[4096];
    struct exec_ctx exec = {.run = ld_test.b.ctx};
    state.exec = &exec;
    mem_runtime *runtime = exec.run.runtime;
    const uint32_t grant = mem_grant_of(runtime, exec.run.account);
    enum : uint32_t { PUTS = 12 * TMP_EXTENT_BYTES / sizeof bytes };
    CN_CHECK(ld_stream_open(&state, LD_S_KEYS) == CN_OK);
    for (uint32_t i = 0; i < PUTS; i++) {
        memset(bytes, (int)i, sizeof bytes);
        CN_CHECK(ld_stream_put(&state, LD_S_KEYS, bytes, sizeof bytes) == CN_OK);
    }
    CN_CHECK(ld_stream_seal(&state, LD_S_KEYS) == CN_OK && ld_reader_open(&state, 0, LD_S_KEYS) == CN_OK);
    CN_CHECK(state.readers[0].reader.ahead && mem_grant_of(runtime, exec.run.account) == grant + TMP_DEPTH);
    for (uint32_t i = 0; i < PUTS; i++)
        CN_CHECK(ld_read(&state, 0, bytes, sizeof bytes) == CN_OK && bytes[0] == (uint8_t)i &&
                 bytes[4095] == (uint8_t)i);
    CN_CHECK(ld_read(&state, 0, bytes, 1) == CN_EOF);
    ld_reader_close(&state, 0);
    ld_stream_drop(&state, LD_S_KEYS);
    CN_CHECK(mem_grant_of(runtime, exec.run.account) == grant);
}

static void vector_grant_body(void *, uint32_t, int *failed)
{
    static struct ld_state state;
    struct exec_ctx exec = {.run = ld_test.b.ctx};
    state.exec = &exec;
    const uint32_t grant = mem_grant_of(exec.run.runtime, exec.run.account);
    CN_CHECK(ld_sort_open(&state, 32) == CN_OK);
    uint64_t id = 19;
    CN_CHECK(ld_vec_open(&state, &state.prop_ids, sizeof id) == CN_OK);
    CN_CHECK(ld_vec_put(&state.prop_ids, 0, &id) == CN_OK);
    ld_sort_close(&state);
    const uint32_t held = mem_grant_of(exec.run.runtime, exec.run.account);
    ld_vec_close(&state.prop_ids);
    CN_CHECK(held > grant && mem_grant_of(exec.run.runtime, exec.run.account) == grant);
}

static void staged_body(void *, uint32_t, int *failed)
{
    static struct ld_state state;
    static uint8_t bytes[MEM_SLAB_BYTES], result[MEM_SLAB_BYTES];
    struct exec_ctx exec = {.run = ld_test.b.ctx};
    state.exec = &exec;
    uint32_t grant = mem_grant_of(exec.run.runtime, exec.run.account);
    CN_CHECK(ld_stream_open(&state, LD_S_IN) == CN_OK);
    bytes[0] = 17;
    CN_CHECK(ld_stream_put(&state, LD_S_IN, bytes, 2) == CN_OK);
    CN_CHECK(ld_stream_put(&state, LD_S_IN, bytes, MEM_SLAB_BYTES - 16) == CN_OK);
    CN_CHECK(state.streams[LD_S_IN].length == 0);
    CN_CHECK(ld_stream_put(&state, LD_S_IN, bytes, sizeof bytes) == CN_OK);
    CN_CHECK(ld_stream_seal(&state, LD_S_IN) == CN_OK && ld_reader_open(&state, 0, LD_S_IN) == CN_OK);
    CN_CHECK(ld_read(&state, 0, result, sizeof result) == CN_OK);
    CN_CHECK(result[0] == 17 && result[2] == 17 && result[MEM_SLAB_BYTES - 14] == 17);
    CN_CHECK(ld_read(&state, 0, result, MEM_SLAB_BYTES - 14) == CN_OK && ld_read(&state, 0, result, 1) == CN_EOF);
    ld_reader_close(&state, 0);
    ld_stream_drop(&state, LD_S_IN);
    CN_CHECK(ld_stream_open(&state, LD_S_IN) == CN_OK);
    for (uint32_t i = 0; i < 18000; i++) {
        uint8_t key[16], val[4];
        base_put_be64(key, i % 3);
        base_put_be64(key + 8, (i / 3) % 300);
        base_put_le32(val, i);
        CN_CHECK(ld_put_var(&state, LD_S_IN, key, sizeof key, val, 4) == CN_OK);
    }
    CN_CHECK(ld_stream_seal(&state, LD_S_IN) == CN_OK);
    CN_CHECK(ld_radix_sort(&state, LD_S_IN, 16) == CN_OK && state.radix);
    state.work.ptr = bytes;
    state.pay.ptr = result;
    for (uint32_t i = 0; i < 18000; i++) {
        CN_CHECK(ld_build_next(&state, 16) == CN_OK);
        CN_CHECK(base_le32(result) == i / 6000 + (i / 20 % 300) * 3 + i % 20 * 900);
    }
    CN_CHECK(ld_build_next(&state, 16) == CN_EOF);
    ld_sort_close(&state);
    // A wide id in a compact stream must keep both halves, including the escape value.
    CN_CHECK(ld_stream_open(&state, LD_S_PROPS) == CN_OK);
    const uint64_t props[] = {7, UINT32_MAX, UINT64_C(1) << 40};
    for (uint32_t i = 0; i < 3; i++) {
        uint8_t key[16];
        base_put_be64(key, props[i]);
        base_put_be64(key + 8, 42);
        CN_CHECK(ld_put_var(&state, LD_S_PROPS, key, sizeof key, bytes, 1) == CN_OK);
    }
    CN_CHECK(state.wide[LD_S_PROPS] && ld_stream_seal(&state, LD_S_PROPS) == CN_OK);
    CN_CHECK(ld_pass_sort_props(&state) == CN_OK && !state.radix);
    for (uint32_t i = 0; i < 3; i++) {
        CN_CHECK(ld_build_next(&state, 16) == CN_OK);
        CN_CHECK(base_be64(bytes) == props[i] && base_be64(bytes + 8) == 42);
    }
    CN_CHECK(ld_build_next(&state, 16) == CN_EOF);
    ld_sort_close(&state);
    CN_CHECK(mem_grant_of(exec.run.runtime, exec.run.account) == grant);
}

CN_TEST(u_ld_staged_stream)
{
    run_fixture(failed, staged_body);
}

CN_TEST(u_ld_rank_unstage)
{
    run_fixture(failed, rank_unstage_body);
}

CN_TEST(u_ld_reader_ahead)
{
    run_fixture(failed, reader_ahead_body);
}

CN_TEST(u_ld_vector_grant)
{
    run_fixture(failed, vector_grant_body);
}

CN_TEST(u_ld_sort_grant)
{
    run_fixture(failed, sort_grant_body);
}

CN_TEST(u_ld_rels_scale)
{
    run_fixture(failed, rels_big_body);
}

/* Whether a large string value, read back through its reference, is len bytes of ch. */
static bool lob_is(struct txn *txn, cn_slice value_enc, char ch, uint64_t len)
{
    lob_loc loc;
    if (store_row_lob(txn, value_enc, &loc) != CN_OK) return false;
    val_ref body = {.tag = FMT_TAG_LOB_REF};
    memcpy(body.u.raw, &loc, sizeof loc);
    struct val_reader reader;
    uint64_t total = 0;
    if (val_reader_open(&reader, &body, &ld_test.b.ctx) != CN_OK) return false;
    for (;;) {
        static uint8_t piece[4096];
        uint32_t got = 0;
        const cn_status status = val_reader_read(&reader, piece, sizeof piece, &got);
        for (uint32_t i = 0; i < got; i++)
            if (piece[i] != (uint8_t)ch) return false;
        total += got;
        if (status == CN_EOF) break;
        if (status != CN_OK) return false;
    }
    return total == len;
}

#define HUGE_BYTES (5u * 1024u * 1024u)
static char csv_huge[HUGE_BYTES + 128];

/* A 5 MiB string on a node and on a relationship: large values through the temp large value path. */
static void huge_body(void *, uint32_t, int *failed)
{
    size_t len = (size_t)snprintf(csv_huge, sizeof csv_huge, "id,name,age\n1,");
    memset(csv_huge + len, 'x', HUGE_BYTES);
    len += HUGE_BYTES;
    len += (size_t)snprintf(csv_huge + len, sizeof csv_huge - len, ",9\n");
    static char rel[HUGE_BYTES + 64];
    size_t rlen = (size_t)snprintf(rel, sizeof rel, "src,dst,since\n1,1,");
    memset(rel + rlen, 'x', HUGE_BYTES);
    rlen += HUGE_BYTES;
    rlen += (size_t)snprintf(rel + rlen, sizeof rel - rlen, "\n");
    rel_columns = 3;
    struct ld_result result = {0};
    CN_CHECK(load_full(csv_huge, len, rel, rlen, "huge", 0, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 1 && result.rels_loaded == 1);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "huge", &found);
    CN_CHECK(found);
    struct prop_read read;
    CN_CHECK(node_prop(txn, graph, 0, prop_id(txn, "name"), &read) && read.lob);
    CN_CHECK(lob_is(txn, read.value, 'x', HUGE_BYTES));
    const uint64_t type = rel_type_id(txn), since = prop_id(txn, "since");
    CN_CHECK(rel_prop(txn, graph, 0, type, 0, 0, since, &read) && read.lob);
    CN_CHECK(lob_is(txn, read.value, 'x', HUGE_BYTES));
    txn_rollback(txn);
}

/* A key of 2,000 bytes: the sorters take it whole, and the node reads back. */
static void key2000_body(void *, uint32_t, int *failed)
{
    static char text[2000 + 64];
    size_t len = (size_t)snprintf(text, sizeof text, "id,name,age\n");
    memset(text + len, 'k', 2000);
    len += 2000;
    len += (size_t)snprintf(text + len, sizeof text - len, ",Ann,34\n");
    struct ld_result result = {0};
    CN_CHECK(load_text(text, len, "longkey", 0, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 1);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "longkey", &found);
    CN_CHECK(found);
    struct prop_read read;
    CN_CHECK(node_prop(txn, graph, 0, prop_id(txn, "name"), &read) && name_is(read.value, "Ann"));
    CN_CHECK(node_prop(txn, graph, 0, prop_id(txn, "id"), &read) && read.lob && lob_is(txn, read.value, 'k', 2000));
    txn_rollback(txn);
    CN_CHECK(load_text(text, len, "longkey", 1, ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(strstr(ld_test.b.ctx.error->message, "already exists") != nullptr);

    static char people[200100], rel[200100];
    size_t n = (size_t)snprintf(people, sizeof people, "id,name,age\n");
    size_t r = (size_t)snprintf(rel, sizeof rel, "src,dst,since\n");
    for (unsigned i = 0; i < 2; i++) {
        memset(people + n, 'k', 100000);
        memset(rel + r, 'k', 100000);
        n += 100000;
        r += 100000;
        n += (size_t)snprintf(people + n, sizeof people - n, "%s", i ? "a,A,1\n" : "b,B,2\n");
        r += (size_t)snprintf(rel + r, sizeof rel - r, "%s", i ? "b,2026\n" : "a,");
    }
    CN_CHECK(load_full(people, n, rel, r, "tails", 0, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 2 && result.rels_loaded == 1);
    CN_CHECK(read_begin(&txn) == CN_OK);
    uint64_t tails = graph_of(txn, "tails", &found);
    CN_CHECK(found && node_prop(txn, tails, 0, prop_id(txn, "name"), &read) && name_is(read.value, "A"));
    CN_CHECK(rel_prop(txn, tails, 0, rel_type_id(txn), 1, 0, prop_id(txn, "since"), &read));
    txn_rollback(txn);
}

#define WIDE_RELS 3200u
static char csv_wide[WIDE_RELS * 24 + 64];

/* 3,200 relationship properties on one relationship source: each its own property, each counted. */
static void wide_rel_body(void *, uint32_t, int *failed)
{
    static const char persons[] = "id,name,age\n1,Ann,34\n2,Bob,41\n";
    size_t len = (size_t)snprintf(csv_wide, sizeof csv_wide, "src,dst");
    for (uint32_t i = 0; i < WIDE_RELS; i++) len += (size_t)snprintf(csv_wide + len, sizeof csv_wide - len, ",p%u", i);
    len += (size_t)snprintf(csv_wide + len, sizeof csv_wide - len, "\n1,2");
    for (uint32_t i = 0; i < WIDE_RELS; i++)
        len += (size_t)snprintf(csv_wide + len, sizeof csv_wide - len, ",%u", i % 9 + 1);
    len += (size_t)snprintf(csv_wide + len, sizeof csv_wide - len, "\n");
    rel_columns = WIDE_RELS + 2;
    struct ld_result result = {0};
    const cn_status status =
        load_full(persons, sizeof persons - 1, csv_wide, len, "wide", 0, ld_test.b.ctx.account, &result);
    rel_columns = 3;
    CN_CHECK(status == CN_OK);
    CN_CHECK(result.rels_loaded == 1);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "wide", &found);
    CN_CHECK(found);
    const uint64_t type = rel_type_id(txn);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, prop_id(txn, "p2999"), 2) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, prop_id(txn, "p3199"), 2) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, prop_id(txn, "p0"), 2) == 1);
    struct prop_read read;
    int64_t value = 0;
    CN_CHECK(rel_prop(txn, graph, 0, type, 1, 0, prop_id(txn, "p2999"), &read) && decode_int(read.value, &value) &&
             value == 2999 % 9 + 1);
    txn_rollback(txn);
}

/* A node source of 6,000 columns (id, then p1 to p5999) and 2,000 rows, nearly all cells empty: each row sets p3000 and
 * p5999 only. The load's time is the check. */
enum : uint32_t { WIDE_NODE_COLUMNS = 6000, WIDE_NODE_ROWS = 2000 };
static char csv_node_wide[WIDE_NODE_ROWS * (WIDE_NODE_COLUMNS + 16) + 65536];

static void wide_node_body(void *, uint32_t, int *failed)
{
    size_t len = (size_t)snprintf(csv_node_wide, sizeof csv_node_wide, "id");
    for (uint32_t c = 1; c < WIDE_NODE_COLUMNS; c++)
        len += (size_t)snprintf(csv_node_wide + len, sizeof csv_node_wide - len, ",p%u", c);
    csv_node_wide[len++] = '\n';
    for (uint32_t r = 1; r <= WIDE_NODE_ROWS; r++) {
        len += (size_t)snprintf(csv_node_wide + len, sizeof csv_node_wide - len, "%u", r);
        for (uint32_t c = 1; c < WIDE_NODE_COLUMNS; c++) {
            if (c == 3000)
                len += (size_t)snprintf(csv_node_wide + len, sizeof csv_node_wide - len, ",%u", r);
            else if (c == WIDE_NODE_COLUMNS - 1)
                len += (size_t)snprintf(csv_node_wide + len, sizeof csv_node_wide - len, ",y");
            else
                csv_node_wide[len++] = ',';
        }
        csv_node_wide[len++] = '\n';
    }
    node_columns = WIDE_NODE_COLUMNS;
    struct ld_result result = {0};
    const cn_status status = load_full(csv_node_wide, len, nullptr, 0, "wide_nodes", 0, ld_test.b.ctx.account, &result);
    node_columns = 3;
    CN_CHECK(status == CN_OK);
    CN_CHECK(result.nodes_loaded == WIDE_NODE_ROWS);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "wide_nodes", &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == WIDE_NODE_ROWS);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, prop_id(txn, "p3000"), 1) == WIDE_NODE_ROWS);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, prop_id(txn, "p5999"), 1) == WIDE_NODE_ROWS);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, prop_id(txn, "p1"), 1) == 0);
    txn_rollback(txn);
}

CN_TEST(u_ld_wide_props)
{
    run_fixture(failed, wide_node_body);
}

CN_TEST(u_ld_huge_values)
{
    run_fixture(failed, huge_body);
}

CN_TEST(u_ld_long_key)
{
    uint8_t key[12], next[12];
    ld_position(key, 65536, UINT64_MAX);
    ld_position(next, 65537, 0);
    CN_CHECK(base_be64(key) >> 32 == 65536 && base_be64(key + 4) == UINT64_MAX && memcmp(key, next, 12) < 0);
    run_fixture(failed, key2000_body);
}

CN_TEST(u_ld_wide_rels)
{
    run_fixture(failed, wide_rel_body);
}

/* A source of a list load: its text, its kind, its labels, its key label, its type and ends, and the role of each
 * column. */
struct src_desc {
    struct memory_source memory;
    struct io_source input;
    struct io_options options;
    cn_slice labels[2];
    uint64_t n_labels;
    cn_slice key_label;
    cn_slice type, src_label, dst_label;
    uint8_t kind;
    uint8_t roles[6];
    uint64_t n_columns;
};

/* The sources of a load in list order: list position i is descs[order[i]]. */
struct list_load {
    struct src_desc *descs;
    const uint32_t *order;
    uint32_t n;
};

static cn_slice text_of(const char *text)
{
    return (cn_slice){(const uint8_t *)text, strlen(text)};
}

static void desc_init(struct src_desc *d, const char *text, uint64_t len)
{
    d->memory = (struct memory_source){.bytes = (const uint8_t *)text, .len = len};
    d->input = (struct io_source){
        .read = memory_read, .read_at = memory_read_at, .size = memory_size, .ctx = &d->memory, .ordinal = 0};
    d->options = (struct io_options){.header = true, .delimiter = ',', .quote = '"'};
}

static void desc_labels(struct src_desc *d, const char *first, const char *second)
{
    d->labels[0] = text_of(first);
    d->n_labels = 1;
    if (second != nullptr) {
        d->labels[1] = text_of(second);
        d->n_labels = 2;
    }
}

static void desc_roles(struct src_desc *d, const uint8_t *roles, uint64_t n)
{
    memcpy(d->roles, roles, n);
    d->n_columns = n;
}

static cn_status desc_label(void *ctx, uint64_t index, cn_slice *out)
{
    const struct src_desc *d = ctx;
    if (index >= d->n_labels) return CN_ERR_ARGUMENT;
    *out = d->labels[index];
    return CN_OK;
}

static cn_status desc_column(void *ctx, uint64_t index, struct ld_column *out)
{
    const struct src_desc *d = ctx;
    if (index >= d->n_columns) return CN_ERR_ARGUMENT;
    *out = (struct ld_column){.role = d->roles[index]};
    return CN_OK;
}

static cn_status list_source(void *ctx, uint32_t index, struct ld_source *out)
{
    const struct list_load *load = ctx;
    if (index >= load->n) return CN_ERR_ARGUMENT;
    struct src_desc *d = &load->descs[load->order[index]];
    *out = (struct ld_source){.input = &d->input,
                              .options = &d->options,
                              .labels = {.n = d->n_labels, .get = desc_label, .ctx = d},
                              .key_label = d->key_label,
                              .type = d->type,
                              .src_label = d->src_label,
                              .dst_label = d->dst_label,
                              .n_columns = d->n_columns,
                              .column = desc_column,
                              .column_ctx = d,
                              .kind = d->kind,
                              .format = IO_FMT_CSV};
    return CN_OK;
}

/* Runs the load of the descriptors, listed by order, into the graph named name. */
static cn_status load_list(struct src_desc *descs, const uint32_t *order, uint32_t n, const char *name,
                           mem_account account, struct ld_result *result)
{
    for (uint32_t i = 0; i < n; i++) descs[order[i]].memory.pos = 0;
    static struct list_load load;
    load = (struct list_load){.descs = descs, .order = order, .n = n};
    struct ld_spec job_spec = {.graph = text_of(name), .n_sources = n, .source = list_source, .ctx = &load};
    return run_load(&job_spec, 0, account, result);
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name)
{
    bool found = false;
    uint64_t id = 0;
    const struct base_src src = base_src_slice(&(const cn_slice){(const uint8_t *)name, strlen(name)});
    return store_name_find(txn, kind, &src, &found, &id) == CN_OK && found ? id : 0;
}

static uint64_t be_of(const uint8_t *at)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value = value << 8 | at[i];
    return value;
}

/* The rows of a keyspace whose key starts with part, after the graph. The key of the first row is copied to first. */
static uint64_t prefix_rows(struct txn *txn, uint16_t keyspace, uint64_t graph, const uint8_t *part, uint32_t part_len,
                            uint8_t *first, uint32_t first_cap, uint32_t *first_len)
{
    uint8_t lo[42] = {0}, hi[42];
    memset(hi, 0xFF, sizeof hi);
    lo[0] = (uint8_t)(keyspace >> 8);
    lo[1] = (uint8_t)keyspace;
    hi[0] = lo[0];
    hi[1] = lo[1];
    put_be(lo + 2, graph);
    put_be(hi + 2, graph);
    memcpy(lo + 10, part, part_len);
    memcpy(hi + 10, part, part_len);
    static struct store_iter iter;
    uint64_t total = 0;
    *first_len = 0;
    if (store_iter_open(&iter, txn, &ld_test.b.ctx, keyspace, graph, 0, (cn_slice){lo, sizeof lo},
                        (cn_slice){hi, sizeof hi}, nullptr) != CN_OK)
        return UINT64_MAX;
    const struct store_rows *rows = nullptr;
    cn_status status;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK) {
        for (uint32_t i = 0; i < rows->n; i++) {
            if (total == 0 && first_cap >= rows->row[i].key.len) {
                memcpy(first, rows->row[i].key.ptr, rows->row[i].key.len);
                *first_len = (uint32_t)rows->row[i].key.len;
            }
            total++;
        }
    }
    store_iter_close(&iter);
    return status == CN_EOF ? total : UINT64_MAX;
}

/* The load of multi_body, in one graph: Company ACME is node 0 (its label sorts before Person), the Person keys 1, 2
 * and 3 are nodes 1 to 3, whatever the order of the sources. */
static void check_multi_graph(struct txn *txn, const char *name, int *failed)
{
    bool found = false;
    const uint64_t graph = graph_of(txn, name, &found);
    CN_CHECK(found);
    const uint64_t person = name_id(txn, FMT_NAME_LABEL, "Person"), company = name_id(txn, FMT_NAME_LABEL, "Company"),
                   student = name_id(txn, FMT_NAME_LABEL, "Student");
    CN_CHECK(person != 0 && company != 0 && student != 0);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 4);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, person, 0) == 3);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, company, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, student, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, 0, 0) == 2);

    const uint64_t name_prop = prop_id(txn, "name"), id_prop = prop_id(txn, "id"), city = prop_id(txn, "city"),
                   since = prop_id(txn, "since");
    struct prop_read read;
    int64_t value = 0;
    CN_CHECK(node_prop(txn, graph, 0, name_prop, &read) && name_is(read.value, "ACME"));
    CN_CHECK(node_prop(txn, graph, 0, city, &read) && name_is(read.value, "Paris"));
    CN_CHECK(node_prop(txn, graph, 1, name_prop, &read) && name_is(read.value, "Ann"));
    CN_CHECK(node_prop(txn, graph, 1, id_prop, &read) && decode_int(read.value, &value) && value == 1);
    CN_CHECK(node_prop(txn, graph, 2, name_prop, &read) && name_is(read.value, "Bob"));
    CN_CHECK(node_prop(txn, graph, 3, name_prop, &read) && name_is(read.value, "Cy"));

    // KNOWS from Ann to Bob and WORKS_AT from Ann to ACME: each one out and in, once, with its property.
    const uint64_t knows = name_id(txn, FMT_NAME_RTYPE, "KNOWS"), works = name_id(txn, FMT_NAME_RTYPE, "WORKS_AT");
    CN_CHECK(knows != 0 && works != 0);
    uint8_t part[24], first[64];
    uint32_t first_len = 0;
    put_be(part, 1);
    put_be(part + 8, knows);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, 16, first, sizeof first, &first_len) == 1 && first_len == 42);
    const uint64_t knows_rel = be_of(first + 34);
    CN_CHECK(rel_prop(txn, graph, 1, knows, 2, knows_rel, since, &read) && decode_int(read.value, &value) &&
             value == 2019);
    put_be(part + 8, works);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, 16, first, sizeof first, &first_len) == 1);
    const uint64_t works_rel = be_of(first + 34);
    CN_CHECK(rel_prop(txn, graph, 1, works, 0, works_rel, since, &read) && decode_int(read.value, &value) &&
             value == 2015);
    put_be(part, 2);
    put_be(part + 8, knows);
    CN_CHECK(prefix_rows(txn, FMT_KS_IN, graph, part, 16, first, sizeof first, &first_len) == 1);
    put_be(part, 0);
    put_be(part + 8, works);
    CN_CHECK(prefix_rows(txn, FMT_KS_IN, graph, part, 16, first, sizeof first, &first_len) == 1);
    put_be(part, knows);
    CN_CHECK(prefix_rows(txn, FMT_KS_RTYPE, graph, part, 8, first, sizeof first, &first_len) == 1);
    put_be(part, works);
    CN_CHECK(prefix_rows(txn, FMT_KS_RTYPE, graph, part, 8, first, sizeof first, &first_len) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, knows, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, works, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_PROP_VALUES, since, 2) == 2);
}

/* Two Person sources (one of them also a Student) and a Company source, keyed by name, and two relationship sources,
 * one of them listed first. Whether listed forward or backward, the graphs have the same ids. */
static void multi_body(void *, uint32_t, int *failed)
{
    static const char knows[] = "src,dst,since\n1,2,2019\n";
    static const char works[] = "src,dst,since\n1,ACME,2015\n";
    static const char people[] = "id,name,age\n1,Ann,34\n2,Bob,41\n";
    static const char firms[] = "name,city\nACME,Paris\n";
    static const char students[] = "id,name,age\n3,Cy,20\n";
    static const uint8_t rel_roles[3] = {LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_PROPERTY};
    static const uint8_t person_roles[3] = {LD_COL_KEY, LD_COL_PROPERTY, LD_COL_PROPERTY};
    static const uint8_t firm_roles[2] = {LD_COL_KEY, LD_COL_PROPERTY};
    static struct src_desc descs[5];

    desc_init(&descs[0], knows, sizeof knows - 1);
    descs[0].kind = LD_RELS;
    descs[0].type = text_of("KNOWS");
    descs[0].src_label = text_of("Person");
    descs[0].dst_label = text_of("Person");
    desc_roles(&descs[0], rel_roles, 3);

    desc_init(&descs[1], works, sizeof works - 1);
    descs[1].kind = LD_RELS;
    descs[1].type = text_of("WORKS_AT");
    descs[1].src_label = text_of("Person");
    descs[1].dst_label = text_of("Company");
    desc_roles(&descs[1], rel_roles, 3);

    desc_init(&descs[2], people, sizeof people - 1);
    descs[2].kind = LD_NODES;
    desc_labels(&descs[2], "Person", nullptr);
    descs[2].key_label = text_of("Person");
    desc_roles(&descs[2], person_roles, 3);

    desc_init(&descs[3], firms, sizeof firms - 1);
    descs[3].kind = LD_NODES;
    desc_labels(&descs[3], "Company", nullptr);
    descs[3].key_label = text_of("Company");
    desc_roles(&descs[3], firm_roles, 2);

    desc_init(&descs[4], students, sizeof students - 1);
    descs[4].kind = LD_NODES;
    desc_labels(&descs[4], "Person", "Student");
    descs[4].key_label = text_of("Person");
    desc_roles(&descs[4], person_roles, 3);

    static const uint32_t forward[5] = {0, 1, 2, 3, 4};
    static const uint32_t backward[5] = {4, 3, 2, 1, 0};
    struct ld_result result = {0};
    CN_CHECK(load_list(descs, forward, 5, "m1", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 4 && result.rels_loaded == 2);
    CN_CHECK(load_list(descs, backward, 5, "m2", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 4 && result.rels_loaded == 2);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    check_multi_graph(txn, "m1", failed);
    check_multi_graph(txn, "m2", failed);
    txn_rollback(txn);
}

/* A node source keyed by two columns (integer, string), and a relationship source naming both columns of each end. A
 * duplicate on the pair fails the load; rows equal on one column only are different nodes. */
static void composite_body(void *, uint32_t, int *failed)
{
    static const char items[] = "a,b,v\n1,x,10\n1,y,11\n2,x,12\n";
    static const char links[] = "sa,sb,da,db,w\n1,y,2,x,5\n";
    static const char dup[] = "a,b,v\n1,x,10\n1,x,11\n";
    static const uint8_t item_roles[3] = {LD_COL_KEY, LD_COL_KEY, LD_COL_PROPERTY};
    static const uint8_t link_roles[5] = {LD_COL_SRC_KEY, LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_DST_KEY,
                                          LD_COL_PROPERTY};
    static struct src_desc descs[2];
    desc_init(&descs[0], items, sizeof items - 1);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "Item", nullptr);
    descs[0].key_label = text_of("Item");
    desc_roles(&descs[0], item_roles, 3);
    desc_init(&descs[1], links, sizeof links - 1);
    descs[1].kind = LD_RELS;
    descs[1].type = text_of("LINKS");
    descs[1].src_label = text_of("Item");
    descs[1].dst_label = text_of("Item");
    desc_roles(&descs[1], link_roles, 5);

    static const uint32_t order[2] = {0, 1};
    struct ld_result result = {0};
    CN_CHECK(load_list(descs, order, 2, "c", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 3 && result.rels_loaded == 1);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "c", &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 3);
    // (1, x), (1, y) and (2, x) are nodes 0, 1 and 2 in key order.
    struct prop_read read;
    int64_t value = 0;
    CN_CHECK(node_prop(txn, graph, 0, prop_id(txn, "b"), &read) && name_is(read.value, "x"));
    CN_CHECK(node_prop(txn, graph, 1, prop_id(txn, "b"), &read) && name_is(read.value, "y"));
    CN_CHECK(node_prop(txn, graph, 1, prop_id(txn, "a"), &read) && decode_int(read.value, &value) && value == 1);
    CN_CHECK(node_prop(txn, graph, 2, prop_id(txn, "a"), &read) && decode_int(read.value, &value) && value == 2);
    // The link from (1, y), node 1, to (2, x), node 2.
    uint8_t part[24], first[64];
    uint32_t first_len = 0;
    put_be(part, 1);
    put_be(part + 8, name_id(txn, FMT_NAME_RTYPE, "LINKS"));
    put_be(part + 16, 2);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, 24, first, sizeof first, &first_len) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, 0, 0) == 1);
    txn_rollback(txn);

    static struct src_desc dup_desc[1];
    desc_init(&dup_desc[0], dup, sizeof dup - 1);
    dup_desc[0].kind = LD_NODES;
    desc_labels(&dup_desc[0], "Item", nullptr);
    dup_desc[0].key_label = text_of("Item");
    desc_roles(&dup_desc[0], item_roles, 3);
    static const uint32_t dup_order[1] = {0};
    CN_CHECK(load_list(dup_desc, dup_order, 1, "c2", ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(read_begin(&txn) == CN_OK);
    graph_of(txn, "c2", &found);
    CN_CHECK(!found);
    txn_rollback(txn);
}

/* A node source without a key, listed first, next to a keyed one. The unkeyed nodes take the ids after the keyed ones,
 * in their input order. */
static void unkeyed_body(void *, uint32_t, int *failed)
{
    static const char people[] = "id,name\n1,Ann\n2,Bob\n";
    static const char tags[] = "tag\nx\ny\n";
    static const uint8_t person_roles[2] = {LD_COL_KEY, LD_COL_PROPERTY};
    static const uint8_t tag_roles[1] = {LD_COL_PROPERTY};
    static struct src_desc descs[2];
    desc_init(&descs[0], people, sizeof people - 1);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], person_roles, 2);
    desc_init(&descs[1], tags, sizeof tags - 1);
    descs[1].kind = LD_NODES;
    desc_labels(&descs[1], "Tag", nullptr);
    desc_roles(&descs[1], tag_roles, 1);

    static const uint32_t order[2] = {1, 0};
    struct ld_result result = {0};
    CN_CHECK(load_list(descs, order, 2, "u", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 4);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "u", &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 4);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, name_id(txn, FMT_NAME_LABEL, "Tag"), 0) == 2);
    struct prop_read read;
    const uint64_t name_prop = prop_id(txn, "name"), tag = prop_id(txn, "tag");
    CN_CHECK(node_prop(txn, graph, 0, name_prop, &read) && name_is(read.value, "Ann"));
    CN_CHECK(node_prop(txn, graph, 1, name_prop, &read) && name_is(read.value, "Bob"));
    CN_CHECK(node_prop(txn, graph, 2, tag, &read) && name_is(read.value, "x"));
    CN_CHECK(node_prop(txn, graph, 3, tag, &read) && name_is(read.value, "y"));
    CN_CHECK(!node_prop(txn, graph, 2, name_prop, &read));
    txn_rollback(txn);
}

/* Sources with no rows: a node source with only its header, alone and next to a node source with rows. A relationship
 * source with only its header, next to the nodes. A relationship-only load with no rows, and one with rows whose ends
 * are missing. */
static void empty_body(void *, uint32_t, int *failed)
{
    static const char none[] = "id,name\n";
    static const char people[] = "id,name\n1,Ann\n2,Bob\n";
    static const char rel_none[] = "src,dst,since\n";
    static const char rel_rows[] = "src,dst,since\n1,2,2019\n";
    static const uint8_t person_roles[2] = {LD_COL_KEY, LD_COL_PROPERTY};
    static const uint8_t rel_roles[3] = {LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_PROPERTY};
    static struct src_desc descs[4];
    desc_init(&descs[0], none, sizeof none - 1);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], person_roles, 2);
    desc_init(&descs[1], people, sizeof people - 1);
    descs[1].kind = LD_NODES;
    desc_labels(&descs[1], "Person", nullptr);
    descs[1].key_label = text_of("Person");
    desc_roles(&descs[1], person_roles, 2);
    desc_init(&descs[2], rel_none, sizeof rel_none - 1);
    descs[2].kind = LD_RELS;
    descs[2].type = text_of("KNOWS");
    descs[2].src_label = text_of("Person");
    descs[2].dst_label = text_of("Person");
    desc_roles(&descs[2], rel_roles, 3);
    desc_init(&descs[3], rel_rows, sizeof rel_rows - 1);
    descs[3].kind = LD_RELS;
    descs[3].type = text_of("KNOWS");
    descs[3].src_label = text_of("Person");
    descs[3].dst_label = text_of("Person");
    desc_roles(&descs[3], rel_roles, 3);

    struct ld_result result = {0};
    static const uint32_t only_none[1] = {0};
    CN_CHECK(load_list(descs, only_none, 1, "e1", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.rows_read == 0 && result.nodes_loaded == 0 && result.rels_loaded == 0);
    static const uint32_t none_and_rows[2] = {0, 1};
    CN_CHECK(load_list(descs, none_and_rows, 2, "e2", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 2 && result.rels_loaded == 0);
    static const uint32_t rows_and_no_rels[2] = {1, 2};
    CN_CHECK(load_list(descs, rows_and_no_rels, 2, "e3", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 2 && result.rels_loaded == 0);
    static const uint32_t rel_only_empty[1] = {2};
    CN_CHECK(load_list(descs, rel_only_empty, 1, "e4", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.rows_read == 0 && result.nodes_loaded == 0);
    static const uint32_t rel_only[1] = {3};
    CN_CHECK(load_list(descs, rel_only, 1, "e5", ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    graph_of(txn, "e1", &found);
    CN_CHECK(!found);
    graph_of(txn, "e4", &found);
    CN_CHECK(!found);
    graph_of(txn, "e5", &found);
    CN_CHECK(!found);
    const uint64_t graph = graph_of(txn, "e2", &found);
    CN_CHECK(found && stat_of(txn, graph, STAT_NODES, 0, 0) == 2);
    txn_rollback(txn);
}

CN_TEST(u_ld_empty_sources)
{
    run_fixture(failed, empty_body);
}

CN_TEST(u_ld_multi_sources)
{
    run_fixture(failed, multi_body);
}

CN_TEST(u_ld_composite_key)
{
    run_fixture(failed, composite_body);
}

CN_TEST(u_ld_unkeyed_nodes)
{
    run_fixture(failed, unkeyed_body);
}

/* The node source of the label test: its key, a property and two label columns, over the constant label Person. */
static const uint8_t label_roles[4] = {LD_COL_KEY, LD_COL_PROPERTY, LD_COL_LABEL, LD_COL_LABEL};
static const char label_rows[] = "id,name,tag,tag2\n1,Ann,Admin,Dev\n2,Bob,,Dev\n3,Cy,,\n4,Dan,Zed,Admin\n";
static const char label_rows_reversed[] = "id,name,tag,tag2\n4,Dan,Zed,Admin\n3,Cy,,\n2,Bob,,Dev\n1,Ann,Admin,Dev\n";
static uint64_t label_fwd[3];

static void label_source(struct src_desc *d, const char *text)
{
    desc_init(d, text, strlen(text));
    d->kind = LD_NODES;
    desc_labels(d, "Person", nullptr);
    d->key_label = text_of("Person");
    desc_roles(d, label_roles, 4);
}

/* The KS_LABEL rows of one label. A key is the label and the node after the graph, 26 bytes in all (prefix_rows pads
 * its bounds to 42). The node of the first row is returned. */
static uint64_t label_rows_of(struct txn *txn, uint64_t graph, uint64_t label, uint64_t *first_node)
{
    uint8_t lo[26], hi[26];
    lo[0] = (uint8_t)(FMT_KS_LABEL >> 8);
    lo[1] = (uint8_t)FMT_KS_LABEL;
    memcpy(hi, lo, 2);
    put_be(lo + 2, graph);
    put_be(hi + 2, graph);
    put_be(lo + 10, label);
    put_be(hi + 10, label);
    memset(lo + 18, 0, 8);
    memset(hi + 18, 0xFF, 8);
    static struct store_iter iter;
    uint64_t total = 0;
    if (store_iter_open(&iter, txn, &ld_test.b.ctx, FMT_KS_LABEL, graph, 0, (cn_slice){lo, sizeof lo},
                        (cn_slice){hi, sizeof hi}, nullptr) != CN_OK)
        return UINT64_MAX;
    const struct store_rows *rows = nullptr;
    cn_status status;
    while ((status = store_iter_next_rows(&iter, &rows)) == CN_OK) {
        for (uint32_t i = 0; i < rows->n; i++) {
            if (total == 0) *first_node = be_of(rows->row[i].key.ptr + 18);
            total++;
        }
    }
    store_iter_close(&iter);
    return status == CN_EOF ? total : UINT64_MAX;
}

/* One load of text into the graph named name, with Admin, Dev and Zed (the data labels, while Person is the constant
 * one) and their counts. The ids of Admin, Dev and Zed go to ids, and the other order gives the same ids. */
static void label_load(const char *text, const char *name, uint64_t *ids, int *failed)
{
    static struct src_desc d;
    label_source(&d, text);
    static const uint32_t order[1] = {0};
    struct ld_result result = {0};
    CN_CHECK(load_list(&d, order, 1, name, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 4);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, name, &found);
    CN_CHECK(found);
    const uint64_t admin = name_id(txn, FMT_NAME_LABEL, "Admin"), dev = name_id(txn, FMT_NAME_LABEL, "Dev"),
                   zed = name_id(txn, FMT_NAME_LABEL, "Zed"), person = name_id(txn, FMT_NAME_LABEL, "Person");
    CN_CHECK(admin != 0 && dev != 0 && zed != 0 && person != 0);
    // The distinct data names are interned in byte order.
    CN_CHECK(admin < dev && dev < zed);
    ids[0] = admin;
    ids[1] = dev;
    ids[2] = zed;
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 4);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, person, 0) == 4);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, admin, 0) == 2);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, dev, 0) == 2);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, zed, 0) == 1);
    // Admin is on Ann (node 0) and on Dan (node 3), so the label has two rows, the first for node 0.
    uint64_t first_node = UINT64_MAX;
    CN_CHECK(label_rows_of(txn, graph, admin, &first_node) == 2 && first_node == 0);
    txn_rollback(txn);
}

static void label_forward_body(void *, uint32_t, int *failed)
{
    label_load(label_rows, "l", label_fwd, failed);
}

static void label_reversed_body(void *, uint32_t, int *failed)
{
    uint64_t ids[3] = {0};
    label_load(label_rows_reversed, "l", ids, failed);
    CN_CHECK(ids[0] == label_fwd[0] && ids[1] == label_fwd[1] && ids[2] == label_fwd[2]);
}

/* Label columns: zero, one and two labels per row, read back by label and by node. The same rows in reversed order, in
 * a graph of their own, give the same label ids. */
CN_TEST(u_ld_label_column)
{
    run_fixture(failed, label_forward_body);
    run_fixture(failed, label_reversed_body);
}

/* The relationship source of the type test: its ends, its type column and a property. */
static const uint8_t type_roles[4] = {LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_TYPE, LD_COL_PROPERTY};
static const char type_people[] = "id,name\n1,Ann\n2,Bob\n3,Cy\n";
static const char type_rows[] = "src,dst,type,since\n1,2,KNOWS,2019\n2,3,LIKES,2020\n1,3,HATES,2021\n";
static const char type_rows_reversed[] = "src,dst,type,since\n1,3,HATES,2021\n2,3,LIKES,2020\n1,2,KNOWS,2019\n";
static uint64_t type_fwd[3];

/* One load of the people and rels into the graph named name. The ids of KNOWS, LIKES and HATES go to ids, in byte
 * order. */
static void type_load(const char *rels, const char *name, uint64_t *ids, int *failed)
{
    static struct src_desc descs[2];
    desc_init(&descs[0], type_people, sizeof type_people - 1);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    static const uint8_t person_roles[2] = {LD_COL_KEY, LD_COL_PROPERTY};
    desc_roles(&descs[0], person_roles, 2);
    desc_init(&descs[1], rels, strlen(rels));
    descs[1].kind = LD_RELS;
    descs[1].src_label = text_of("Person");
    descs[1].dst_label = text_of("Person");
    desc_roles(&descs[1], type_roles, 4);
    static const uint32_t order[2] = {0, 1};
    struct ld_result result = {0};
    CN_CHECK(load_list(descs, order, 2, name, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 3 && result.rels_loaded == 3);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, name, &found);
    CN_CHECK(found);
    const uint64_t knows = name_id(txn, FMT_NAME_RTYPE, "KNOWS"), likes = name_id(txn, FMT_NAME_RTYPE, "LIKES"),
                   hates = name_id(txn, FMT_NAME_RTYPE, "HATES");
    CN_CHECK(knows != 0 && likes != 0 && hates != 0);
    CN_CHECK(hates < knows && knows < likes);
    ids[0] = knows;
    ids[1] = likes;
    ids[2] = hates;
    CN_CHECK(stat_of(txn, graph, STAT_RELS, 0, 0) == 3);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, knows, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, likes, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, hates, 0) == 1);
    // Ann (node 0) to Bob (node 1) is KNOWS, and Ann to Cy (node 2) is HATES: each out and in, under its type.
    uint8_t part[24], first[64];
    uint32_t first_len = 0;
    put_be(part, 0);
    put_be(part + 8, knows);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, 16, first, sizeof first, &first_len) == 1);
    put_be(part + 8, hates);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, 16, first, sizeof first, &first_len) == 1);
    put_be(part, 2);
    put_be(part + 8, likes);
    CN_CHECK(prefix_rows(txn, FMT_KS_IN, graph, part, 16, first, sizeof first, &first_len) == 1);
    put_be(part, likes);
    CN_CHECK(prefix_rows(txn, FMT_KS_RTYPE, graph, part, 8, first, sizeof first, &first_len) == 1);
    txn_rollback(txn);
}

static void type_forward_body(void *, uint32_t, int *failed)
{
    type_load(type_rows, "t", type_fwd, failed);
    // An empty type cell fails the load, and the graph is not made.
    static const char empty[] = "src,dst,type,since\n1,2,,2019\n";
    static struct src_desc descs[2];
    desc_init(&descs[0], type_people, sizeof type_people - 1);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    static const uint8_t person_roles[2] = {LD_COL_KEY, LD_COL_PROPERTY};
    desc_roles(&descs[0], person_roles, 2);
    desc_init(&descs[1], empty, sizeof empty - 1);
    descs[1].kind = LD_RELS;
    descs[1].src_label = text_of("Person");
    descs[1].dst_label = text_of("Person");
    desc_roles(&descs[1], type_roles, 4);
    static const uint32_t order[2] = {0, 1};
    struct ld_result result = {0};
    CN_CHECK(load_list(descs, order, 2, "t_empty", ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    graph_of(txn, "t_empty", &found);
    CN_CHECK(!found);
    txn_rollback(txn);
}

static void type_reversed_body(void *, uint32_t, int *failed)
{
    uint64_t ids[3] = {0};
    type_load(type_rows_reversed, "t", ids, failed);
    CN_CHECK(ids[0] == type_fwd[0] && ids[1] == type_fwd[1] && ids[2] == type_fwd[2]);
}

/* A type column: three types from a column, read back by type, out, in and in the type tree. An empty type cell fails
 * the load and leaves no graph. The same rows in reversed order give the same type ids. */
CN_TEST(u_ld_type_column)
{
    run_fixture(failed, type_forward_body);
    run_fixture(failed, type_reversed_body);
}

static char csv_second[500 * 32 + 64];
static const char append_knows[] = "src,dst,since\n1001,1002,2020\n";

/* The first load: 1,000 Person rows, keys 1 to 1000, on the fast path into the graph g. */
static void append_first(int *failed)
{
    size_t len = (size_t)snprintf(csv_big, sizeof csv_big, "id,name,age\n");
    for (uint32_t i = 1; i <= 1000; i++)
        len += (size_t)snprintf(csv_big + len, sizeof csv_big - len, "%u,n%u,%u\n", i, i, i % 90);
    struct ld_result result = {0};
    CN_CHECK(load_text(csv_big, len, "g", 0, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 1000 && result.path == LD_PATH_FAST);
}

/* A load into g, which holds nodes. The node ids that the store gives continue from the last id taken. */
static cn_status append_load(const char *text, uint64_t len, const char *rels, uint64_t rels_len,
                             struct ld_result *result)
{
    return load_full(text, len, rels, rels_len, "g", ld_test.seq_next[FMT_SEQ_NODE], ld_test.b.ctx.account, result);
}

/* 1,000 nodes loaded on the fast path, then 500 more with a KNOWS relationship among them, appended to the same graph:
 * the totals, the nodes and the relationship read back in both directions, and the statistics. */
static void append_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    size_t len = (size_t)snprintf(csv_second, sizeof csv_second, "id,name,age\n");
    for (uint32_t i = 1001; i <= 1500; i++)
        len += (size_t)snprintf(csv_second + len, sizeof csv_second - len, "%u,m%u,%u\n", i, i, i % 90);
    struct ld_result result = {0};
    CN_CHECK(append_load(csv_second, len, append_knows, sizeof append_knows - 1, &result) == CN_OK);
    CN_CHECK(result.path == LD_PATH_APPEND && result.nodes_loaded == 500 && result.rels_loaded == 1);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found);
    const uint64_t label = label_id(txn, "Person"), type = rel_type_id(txn), id_prop = prop_id(txn, "id"),
                   name_prop = prop_id(txn, "name"), since = prop_id(txn, "since");
    CN_CHECK(label != 0 && type != 0 && id_prop != 0 && name_prop != 0 && since != 0);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 1500);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, label, 0) == 1500);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, 0, 0) == 1);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, type, 0) == 1);

    // The nodes of the first load are 0 to 999, and those of the second load are 1000 to 1499, in key order from key
    // 1001.
    struct prop_read read;
    int64_t value = 0;
    CN_CHECK(node_prop(txn, graph, 0, id_prop, &read) && decode_int(read.value, &value) && value == 1);
    CN_CHECK(node_prop(txn, graph, 0, name_prop, &read) && name_is(read.value, "n1"));
    CN_CHECK(node_prop(txn, graph, 999, id_prop, &read) && decode_int(read.value, &value) && value == 1000);
    CN_CHECK(node_prop(txn, graph, 1000, id_prop, &read) && decode_int(read.value, &value) && value == 1001);
    CN_CHECK(node_prop(txn, graph, 1000, name_prop, &read) && name_is(read.value, "m1001"));
    CN_CHECK(node_prop(txn, graph, 1499, id_prop, &read) && decode_int(read.value, &value) && value == 1500);
    CN_CHECK(!node_prop(txn, graph, 1500, id_prop, &read));

    // The relationship from node 1000 to node 1001, out, in and by type, with its property.
    uint8_t key[64], want[24] = {0};
    uint32_t key_len = 0;
    CN_CHECK(count_rows(txn, FMT_KS_OUT, graph, key, sizeof key, &key_len) == 1 && key_len == 42);
    put_be(want, 1000);
    put_be(want + 8, type);
    put_be(want + 16, 1001);
    CN_CHECK(memcmp(key + 10, want, 24) == 0);
    const uint64_t rel = be_of(key + 34);
    CN_CHECK(count_rows(txn, FMT_KS_IN, graph, key, sizeof key, &key_len) == 1 && key_len == 42);
    put_be(want, 1001);
    put_be(want + 8, type);
    put_be(want + 16, 1000);
    CN_CHECK(memcmp(key + 10, want, 24) == 0 && be_of(key + 34) == rel);
    CN_CHECK(count_rows(txn, FMT_KS_RTYPE, graph, key, sizeof key, &key_len) == 1 && key_len == 34);
    put_be(want, type);
    put_be(want + 8, 1000);
    put_be(want + 16, rel);
    CN_CHECK(memcmp(key + 10, want, 24) == 0);
    CN_CHECK(rel_prop(txn, graph, 1000, type, 1001, rel, since, &read) && decode_int(read.value, &value) &&
             value == 2020);
    txn_rollback(txn);
}

/* A second load with a duplicate key inside its own source fails as on the fast path, and the graph keeps the first
 * load. */
static void append_duplicate_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    static const char dup[] = "id,name,age\n2000,x,1\n2000,y,2\n";
    struct ld_result result = {0};
    CN_CHECK(append_load(dup, sizeof dup - 1, nullptr, 0, &result) == CN_ERR_CONSTRAINT);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 1000);
    struct prop_read read;
    const uint64_t id_prop = prop_id(txn, "id");
    CN_CHECK(id_prop != 0 && !node_prop(txn, graph, 1000, id_prop, &read));
    txn_rollback(txn);
}

/* A list load into g, which holds nodes. The node ids that the store gives continue from the last id taken. */
static cn_status append_list(struct src_desc *descs, const uint32_t *order, uint32_t n, struct ld_result *result)
{
    for (uint32_t i = 0; i < n; i++) descs[order[i]].memory.pos = 0;
    static struct list_load load;
    load = (struct list_load){.descs = descs, .order = order, .n = n};
    struct ld_spec job_spec = {.graph = text_of("g"), .n_sources = n, .source = list_source, .ctx = &load};
    return run_load(&job_spec, ld_test.seq_next[FMT_SEQ_NODE], ld_test.b.ctx.account, result);
}

static void triple_be(uint8_t *at, uint64_t a, uint64_t b, uint64_t c)
{
    put_be(at, a);
    put_be(at + 8, b);
    put_be(at + 16, c);
}

enum : uint32_t { ENDS_NEW = 10, ENDS_PAIRS = 2000, ENDS_BOTH = 20 };
static char csv_ends_new[ENDS_NEW * 16 + 64];
static char csv_ends_pairs[ENDS_PAIRS * 12 + 64];
static char csv_ends_both[ENDS_BOTH * 12 + 64];

/* The graph holds keys 1 to 1000. The load: 10 new persons (keys 1001 to 1010) with the key, 2,000 KNOWS rows between
 * existing persons, and 20 KNOWS rows between a new person and an existing one, both ways. The new persons are nodes
 * 1000 to 1009; the relationships read back in both directions with their real end ids. */
static void existing_ends_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    size_t len = (size_t)snprintf(csv_ends_new, sizeof csv_ends_new, "id,name\n");
    for (uint32_t i = 0; i < ENDS_NEW; i++)
        len += (size_t)snprintf(csv_ends_new + len, sizeof csv_ends_new - len, "%u,p%u\n", 1001 + i, i);
    size_t pairs = (size_t)snprintf(csv_ends_pairs, sizeof csv_ends_pairs, "src,dst\n");
    for (uint32_t i = 1; i <= 1000; i++) {
        pairs += (size_t)snprintf(csv_ends_pairs + pairs, sizeof csv_ends_pairs - pairs, "%u,%u\n", i, i % 1000 + 1);
        pairs +=
            (size_t)snprintf(csv_ends_pairs + pairs, sizeof csv_ends_pairs - pairs, "%u,%u\n", i, (i + 1) % 1000 + 1);
    }
    size_t both = (size_t)snprintf(csv_ends_both, sizeof csv_ends_both, "src,dst\n");
    for (uint32_t i = 0; i < ENDS_BOTH / 2; i++) {
        both += (size_t)snprintf(csv_ends_both + both, sizeof csv_ends_both - both, "%u,%u\n", 1001 + i, 1 + i);
        both += (size_t)snprintf(csv_ends_both + both, sizeof csv_ends_both - both, "%u,%u\n", 1 + i, 1001 + i);
    }
    static struct src_desc descs[3];
    desc_init(&descs[0], csv_ends_new, len);
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], (const uint8_t[]){LD_COL_KEY, LD_COL_PROPERTY}, 2);
    descs[0].kind = LD_NODES;
    for (uint32_t i = 1; i < 3; i++) {
        desc_init(&descs[i], i == 1 ? csv_ends_pairs : csv_ends_both, i == 1 ? pairs : both);
        descs[i].type = text_of("KNOWS");
        descs[i].src_label = text_of("Person");
        descs[i].dst_label = text_of("Person");
        desc_roles(&descs[i], (const uint8_t[]){LD_COL_SRC_KEY, LD_COL_DST_KEY}, 2);
        descs[i].kind = LD_RELS;
    }
    static const uint32_t order[3] = {0, 1, 2};
    struct ld_result result = {0};
    CN_CHECK(append_list(descs, order, 3, &result) == CN_OK);
    CN_CHECK(result.path == LD_PATH_APPEND && result.nodes_loaded == ENDS_NEW &&
             result.rels_loaded == ENDS_PAIRS + ENDS_BOTH);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found);
    const uint64_t label = label_id(txn, "Person"), type = rel_type_id(txn), id_prop = prop_id(txn, "id");
    CN_CHECK(label != 0 && type != 0 && id_prop != 0);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 1010);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, label, 0) == 1010);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, 0, 0) == ENDS_PAIRS + ENDS_BOTH);
    CN_CHECK(stat_of(txn, graph, STAT_RELS, type, 0) == ENDS_PAIRS + ENDS_BOTH);
    uint8_t key[64], part[24], first[64];
    uint32_t key_len = 0, first_len = 0;
    CN_CHECK(count_rows(txn, FMT_KS_OUT, graph, key, sizeof key, &key_len) == ENDS_PAIRS + ENDS_BOTH);
    CN_CHECK(count_rows(txn, FMT_KS_IN, graph, key, sizeof key, &key_len) == ENDS_PAIRS + ENDS_BOTH);

    // Node 0 is key 1 and node 1000 is key 1001. There is a row from key 1 to key 2, and one from key 1001 to key 1 and
    // back.
    struct prop_read read;
    int64_t value = 0;
    CN_CHECK(node_prop(txn, graph, 0, id_prop, &read) && decode_int(read.value, &value) && value == 1);
    CN_CHECK(node_prop(txn, graph, 1000, id_prop, &read) && decode_int(read.value, &value) && value == 1001);
    triple_be(part, 0, type, 1);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, sizeof part, first, sizeof first, &first_len) == 1);
    triple_be(part, 1, type, 0);
    CN_CHECK(prefix_rows(txn, FMT_KS_IN, graph, part, sizeof part, first, sizeof first, &first_len) == 1);
    triple_be(part, 1000, type, 0);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, sizeof part, first, sizeof first, &first_len) == 1);
    triple_be(part, 0, type, 1000);
    CN_CHECK(prefix_rows(txn, FMT_KS_OUT, graph, part, sizeof part, first, sizeof first, &first_len) == 1);
    triple_be(part, 0, type, 1000);
    CN_CHECK(prefix_rows(txn, FMT_KS_IN, graph, part, sizeof part, first, sizeof first, &first_len) == 1);
    txn_rollback(txn);
}

/* A second load with a Person key that the graph holds gives the duplicate error, and the graph keeps the first
 * load. */
static void existing_duplicate_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    static const char dup[] = "id,name\n5,again\n";
    static struct src_desc descs[1];
    desc_init(&descs[0], dup, sizeof dup - 1);
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], (const uint8_t[]){LD_COL_KEY, LD_COL_PROPERTY}, 2);
    descs[0].kind = LD_NODES;
    static const uint32_t order[1] = {0};
    struct ld_result result = {0};
    CN_CHECK(append_list(descs, order, 1, &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(ld_test.b.ctx.error != nullptr &&
             strstr(ld_test.b.ctx.error->message, "already exists in the graph") != nullptr);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 1000);
    txn_rollback(txn);
}

/* A second load whose only source is a KNOWS source from Person, with no Person node in the load and no constraint on
 * Person in the graph. The label of the end has no key to match the graph's nodes with. */
static void no_key_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    static const char pairs[] = "src,dst\n1,2\n";
    static struct src_desc descs[1];
    desc_init(&descs[0], pairs, sizeof pairs - 1);
    descs[0].type = text_of("KNOWS");
    descs[0].src_label = text_of("Person");
    descs[0].dst_label = text_of("Person");
    desc_roles(&descs[0], (const uint8_t[]){LD_COL_SRC_KEY, LD_COL_DST_KEY}, 2);
    descs[0].kind = LD_RELS;
    static const uint32_t order[1] = {0};
    struct ld_result result = {0};
    CN_CHECK(append_list(descs, order, 1, &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(ld_test.b.ctx.error != nullptr &&
             strstr(ld_test.b.ctx.error->message, "its end's label Person has no declared key in the graph") !=
                 nullptr);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == 1000);
    txn_rollback(txn);
}

CN_TEST(u_ld_append_nodes)
{
    run_fixture(failed, append_body);
}

CN_TEST(u_ld_append_duplicate)
{
    run_fixture(failed, append_duplicate_body);
}

CN_TEST(u_ld_append_existing_ends)
{
    run_fixture(failed, existing_ends_body);
}

CN_TEST(u_ld_append_existing_duplicate)
{
    run_fixture(failed, existing_duplicate_body);
}

CN_TEST(u_ld_append_no_key)
{
    run_fixture(failed, no_key_body);
}

enum : uint32_t { KM_PEOPLE = 1500, KM_FIRMS = 60, KM_KNOWS = 2000, KM_WORKS = 1500, KM_LIKES = 1500 };
static char km_people[KM_PEOPLE * 40 + 64];
static char km_firms[KM_FIRMS * 40 + 64];
static char km_knows[KM_KNOWS * 40 + 64];
static char km_works[KM_WORKS * 40 + 64];
static char km_likes[KM_LIKES * 40 + 64];

static void fnv_add(uint64_t *hash, const uint8_t *bytes, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        *hash ^= bytes[i];
        *hash *= 1099511628211ull;
    }
}

/* A hash of every row of a keyspace of graph, with keys taken without the tag and the graph, and of the number of rows.
 * Two graphs loaded alike give the same hash. */
static cn_status digest_rows(struct txn *txn, uint16_t keyspace, uint64_t graph, uint64_t *hash, uint64_t *rows)
{
    uint8_t lo[10] = {0}, hi[42];
    memset(hi, 0xFF, sizeof hi);
    lo[0] = (uint8_t)(keyspace >> 8);
    lo[1] = (uint8_t)keyspace;
    hi[0] = lo[0];
    hi[1] = lo[1];
    put_be(lo + 2, graph);
    put_be(hi + 2, graph);
    static struct store_iter iter;
    *hash = 1469598103934665603ull;
    *rows = 0;
    CN_TRY(store_iter_open(&iter, txn, &ld_test.b.ctx, keyspace, graph, 0, (cn_slice){lo, sizeof lo},
                           (cn_slice){hi, sizeof hi}, nullptr));
    const struct store_rows *batch = nullptr;
    cn_status status = CN_OK;
    while ((status = store_iter_next_rows(&iter, &batch)) == CN_OK) {
        for (uint32_t i = 0; i < batch->n; i++) {
            const cn_slice key = batch->row[i].key, value = batch->row[i].value;
            fnv_add(hash, key.ptr + 10, key.len - 10);
            fnv_add(hash, value.ptr, value.len);
            (*rows)++;
        }
    }
    store_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

enum : uint64_t { PROBE_INDEX = 9001 };
enum probe_by { BY_VALUE, BY_CONSTRAINT, BY_INDEX, PROBE_RUNS };
static char probe_nodes[256], probe_rels[512];
static uint64_t probe_digest[PROBE_RUNS];

/* A uniqueness constraint or an index on Person(id) over the 1,000 persons of append_first, with the KS_KEY entry of
 * each, as its creation leaves them. BY_VALUE only interns its name, so the names of every run take the same ids. */
static bool declare_key(enum probe_by by)
{
    const bool keyed = by != BY_VALUE;
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(ld_test.mgr, 0, nullptr, 1, &txn) != CN_OK || txn_stmt_begin(txn, true, &stmt_no) != CN_OK ||
        store_stmt_open(txn, &ld_test.b.ctx) != CN_OK)
        return false;
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found), label = label_id(txn, "Person"), id = prop_id(txn, "id");
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"person_id", 9}};
    uint64_t con = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, FMT_NAME_SCHEMA, 0, 0, &name, 1, &con)) == CN_WAIT)
        spin(&wait);
    uint8_t body[64], key[FMT_KEY_MAX];
    uint8_t cat[11] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, by == BY_INDEX ? CAT_INDEX : CAT_CONSTRAINT};
    base_wcursor out = {body, body + sizeof body};
    bool ok = found && label != 0 && id != 0 && status == CN_OK && base_wr_u8(&out, 0) && base_wr_u64le(&out, graph) &&
              base_wr_u64le(&out, label) && base_wr_u64le(&out, PROBE_INDEX) &&
              base_wr_u8(&out, by == BY_INDEX ? CAT_INDEX_VALUE : CAT_CONSTRAINT_UNIQUE) &&
              base_wr_u8(&out, CAT_ELEM_NODE) && base_wr_u8(&out, by == BY_CONSTRAINT) && base_wr_u8(&out, 1) &&
              base_wr_u64le(&out, id) && base_wr_u16le(&out, 0);
    put_be(cat + 3, con);
    const val_ref entry = {.tag = FMT_TAG_BYTES, .u.s = {body, (size_t)(out.p - body)}};
    wst = (struct store_wstate){0};
    ok = ok && (!keyed || store_put(txn, &wst, &wait, (cn_slice){cat, sizeof cat}, &entry) == CN_OK);
    const val_ref none = {.tag = FMT_TAG_NULL};
    for (uint64_t node = 0; ok && keyed && node < 1000; node++) {
        const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = graph, .node = node};
        uint32_t len = 0;
        bool present = false, cut = false;
        wst = (struct store_wstate){0};
        ok = store_key_entry(txn, PROBE_INDEX, &id, 1, &owner, key, &len, &present, &cut) == CN_OK && present &&
             store_put(txn, &wst, &wait, (cn_slice){key, len}, &none) == CN_OK;
    }
    ok = txn_stmt_end(txn, ok ? CN_OK : CN_ERR_INTERNAL) == CN_OK && ok;
    if (!ok) {
        txn_rollback(txn);
        return false;
    }
    return txn_test_commit(&ld_test, txn) == CN_OK;
}

/* Over append_first's 1,000 persons, keys 1 to 1000, with what by declares on Person(id): 10 new persons (keys 1001 to
 * 1010), 20 KNOWS rows between a new person and an existing one both ways, and 5 between existing persons. The load
 * reads the key of the 20 existing persons its ends name, and of no other; the graphs match. Then a load repeating key
 * 5 fails with the duplicate error. */
static void probe_run(enum probe_by by, int *failed)
{
    append_first(failed);
    CN_CHECK(declare_key(by));
    size_t nodes = (size_t)snprintf(probe_nodes, sizeof probe_nodes, "id,name\n");
    for (uint32_t i = 0; i < 10; i++)
        nodes += (size_t)snprintf(probe_nodes + nodes, sizeof probe_nodes - nodes, "%u,q%u\n", 1001 + i, i);
    size_t rels = (size_t)snprintf(probe_rels, sizeof probe_rels, "src,dst\n");
    for (uint32_t i = 0; i < 10; i++)
        rels += (size_t)snprintf(probe_rels + rels, sizeof probe_rels - rels, "%u,%u\n%u,%u\n", 1001 + i, 1 + i, 1 + i,
                                 1001 + i);
    for (uint32_t i = 0; i < 5; i++)
        rels += (size_t)snprintf(probe_rels + rels, sizeof probe_rels - rels, "%u,%u\n", 11 + i, 16 + i);
    static struct src_desc descs[2];
    desc_init(&descs[0], probe_nodes, nodes);
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], (const uint8_t[]){LD_COL_KEY, LD_COL_PROPERTY}, 2);
    descs[0].kind = LD_NODES;
    desc_init(&descs[1], probe_rels, rels);
    descs[1].type = text_of("KNOWS");
    descs[1].src_label = text_of("Person");
    descs[1].dst_label = text_of("Person");
    desc_roles(&descs[1], (const uint8_t[]){LD_COL_SRC_KEY, LD_COL_DST_KEY}, 2);
    descs[1].kind = LD_RELS;
    static const uint32_t order[2] = {0, 1};
    struct ld_result result = {0};
    CN_CHECK(append_list(descs, order, 2, &result) == CN_OK);
    CN_CHECK(result.path == LD_PATH_APPEND && result.nodes_loaded == 10 && result.rels_loaded == 25);
    CN_CHECK(ex_read_last == 20 && (by == BY_VALUE ? ex_rows_last <= 1000 : ex_rows_last == 0));

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found && stat_of(txn, graph, STAT_NODES, 0, 0) == 1010 && stat_of(txn, graph, STAT_RELS, 0, 0) == 25);
    static const uint16_t keyspaces[] = {FMT_KS_NODE, FMT_KS_LABEL, FMT_KS_NPROP, FMT_KS_OUT, FMT_KS_IN};
    uint64_t digest = 1469598103934665603ull;
    for (uint32_t i = 0; i < sizeof keyspaces / sizeof keyspaces[0]; i++) {
        uint64_t hash = 0, rows = 0;
        CN_CHECK(digest_rows(txn, keyspaces[i], graph, &hash, &rows) == CN_OK && rows != 0);
        fnv_add(&digest, (const uint8_t *)&hash, sizeof hash);
    }
    probe_digest[by] = digest;
    txn_rollback(txn);

    static const char dup[] = "id,name\n5,again\n";
    desc_init(&descs[0], dup, sizeof dup - 1);
    CN_CHECK(append_list(descs, order, 1, &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(ld_test.b.ctx.error != nullptr &&
             strstr(ld_test.b.ctx.error->message, "already exists in the graph") != nullptr);
}

static void by_value_body(void *, uint32_t, int *failed)
{
    probe_run(BY_VALUE, failed);
}

static void by_constraint_body(void *, uint32_t, int *failed)
{
    probe_run(BY_CONSTRAINT, failed);
}

static void by_index_body(void *, uint32_t, int *failed)
{
    probe_run(BY_INDEX, failed);
}

CN_TEST(u_ld_append_probe)
{
    run_fixture(failed, by_value_body);
    run_fixture(failed, by_constraint_body);
    run_fixture(failed, by_index_body);
    CN_CHECK(probe_digest[BY_VALUE] != 0 && probe_digest[BY_VALUE] == probe_digest[BY_CONSTRAINT] &&
             probe_digest[BY_VALUE] == probe_digest[BY_INDEX]);
}

enum : uint32_t { TAIL_ROWS = ROWS_BIG };

/* TAIL_ROWS persons in rising key order and no index. Ten persons with higher keys: the leaves of the key's values are
 * passed over, but for the last, which the names share, and no key is read. One more with a KNOWS row to the person in
 * the middle: the leaves below that key are passed over and one existing key is read. A person whose key the graph
 * holds is still a duplicate. */
static void append_tail_body(void *, uint32_t, int *failed)
{
    size_t len = (size_t)snprintf(csv_big, sizeof csv_big, "id,name\n");
    for (uint32_t i = 1; i <= TAIL_ROWS; i++)
        len += (size_t)snprintf(csv_big + len, sizeof csv_big - len, "%u,n%u\n", i, i);
    struct ld_result result = {0};
    CN_CHECK(load_text(csv_big, len, "g", 0, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == TAIL_ROWS && result.path == LD_PATH_FAST);

    size_t nodes = (size_t)snprintf(probe_nodes, sizeof probe_nodes, "id,name\n");
    for (uint32_t i = 1; i <= 10; i++)
        nodes += (size_t)snprintf(probe_nodes + nodes, sizeof probe_nodes - nodes, "%u,q%u\n", TAIL_ROWS + i, i);
    CN_CHECK(append_load(probe_nodes, nodes, nullptr, 0, &result) == CN_OK);
    CN_CHECK(result.path == LD_PATH_APPEND && result.nodes_loaded == 10);
    CN_CHECK(ex_read_last == 0 && ex_rows_last < TAIL_ROWS / 4);

    nodes = (size_t)snprintf(probe_nodes, sizeof probe_nodes, "id,name\n%u,q\n", TAIL_ROWS + 11);
    const size_t rels =
        (size_t)snprintf(probe_rels, sizeof probe_rels, "src,dst,since\n%u,%u,2020\n", TAIL_ROWS + 11, TAIL_ROWS / 2);
    CN_CHECK(append_load(probe_nodes, nodes, probe_rels, rels, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 1 && result.rels_loaded == 1);
    CN_CHECK(ex_read_last == 1 && ex_rows_last >= TAIL_ROWS / 2 && ex_rows_last < TAIL_ROWS * 3 / 4);

    nodes = (size_t)snprintf(probe_nodes, sizeof probe_nodes, "id,name\n%u,q\n", TAIL_ROWS / 4);
    CN_CHECK(append_load(probe_nodes, nodes, nullptr, 0, &result) == CN_ERR_CONSTRAINT);
}

/* 1,000 persons whose text keys begin alike, and no index: a load that names one of them reads its key only. */
static void append_alike_body(void *, uint32_t, int *failed)
{
    size_t len = (size_t)snprintf(csv_big, sizeof csv_big, "id,name\n");
    for (uint32_t i = 1; i <= 1000; i++)
        len += (size_t)snprintf(csv_big + len, sizeof csv_big - len, "person-number-%04u,n%u\n", i, i);
    struct ld_result result = {0};
    CN_CHECK(load_text(csv_big, len, "g", 0, ld_test.b.ctx.account, &result) == CN_OK && result.nodes_loaded == 1000);
    static const char nodes[] = "id,name\nperson-number-2000,q\n";
    static const char rels[] = "src,dst,since\nperson-number-2000,person-number-0500,2020\n";
    CN_CHECK(append_load(nodes, sizeof nodes - 1, rels, sizeof rels - 1, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 1 && result.rels_loaded == 1 && ex_read_last == 1);
}

CN_TEST(u_ld_append_tail)
{
    node_columns = 2;
    run_fixture(failed, append_tail_body);
    run_fixture(failed, append_alike_body);
    node_columns = 3;
}

/* Two Person nodes and a Company with a composite key, and five relationship sources: KNOWS, WORKS_AT (a target with a
 * composite key) and LIKES (a source with a composite key). Loaded with the key map and with it refused, the graphs
 * match, row for row in every keyspace, and the load with the refused map does not resolve through it. */
static void keymap_body(void *, uint32_t, int *failed)
{
    size_t people = (size_t)snprintf(km_people, sizeof km_people, "id,name,age\n");
    for (uint32_t i = 1; i <= KM_PEOPLE; i++)
        people += (size_t)snprintf(km_people + people, sizeof km_people - people, "%u,p%u,%u\n", i, i, i % 90);
    size_t firms = (size_t)snprintf(km_firms, sizeof km_firms, "code,name,city\n");
    for (uint32_t i = 1; i <= KM_FIRMS; i++)
        firms += (size_t)snprintf(km_firms + firms, sizeof km_firms - firms, "%u,f%u,C%u\n", i, i, i % 7);
    size_t knows = (size_t)snprintf(km_knows, sizeof km_knows, "src,dst,since\n");
    for (uint32_t i = 0; i < KM_KNOWS; i++) {
        const uint32_t src = i % KM_PEOPLE + 1, dst = i * 7 % KM_PEOPLE + 1;
        if (i % 7 == 0)
            knows += (size_t)snprintf(km_knows + knows, sizeof km_knows - knows, "%u,%u,\n", src, dst);
        else
            knows += (size_t)snprintf(km_knows + knows, sizeof km_knows - knows, "%u,%u,%u\n", src, dst, 2000 + i % 20);
    }
    size_t works = (size_t)snprintf(km_works, sizeof km_works, "src,code,firm,since\n");
    for (uint32_t i = 0; i < KM_WORKS; i++) {
        const uint32_t src = i % KM_PEOPLE + 1, code = i % KM_FIRMS + 1;
        if (i % 5 == 0)
            works += (size_t)snprintf(km_works + works, sizeof km_works - works, "%u,%u,f%u,\n", src, code, code);
        else
            works += (size_t)snprintf(km_works + works, sizeof km_works - works, "%u,%u,f%u,%u\n", src, code, code,
                                      2015 + i % 5);
    }
    size_t likes = (size_t)snprintf(km_likes, sizeof km_likes, "code,firm,dst\n");
    for (uint32_t i = 0; i < KM_LIKES; i++) {
        const uint32_t code = i % KM_FIRMS + 1, dst = i * 3 % KM_PEOPLE + 1;
        likes += (size_t)snprintf(km_likes + likes, sizeof km_likes - likes, "%u,f%u,%u\n", code, code, dst);
    }

    static const uint8_t person_roles[3] = {LD_COL_KEY, LD_COL_PROPERTY, LD_COL_PROPERTY};
    static const uint8_t firm_roles[3] = {LD_COL_KEY, LD_COL_KEY, LD_COL_PROPERTY};
    static const uint8_t knows_roles[3] = {LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_PROPERTY};
    static const uint8_t works_roles[4] = {LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_DST_KEY, LD_COL_PROPERTY};
    static const uint8_t likes_roles[3] = {LD_COL_SRC_KEY, LD_COL_SRC_KEY, LD_COL_DST_KEY};
    static struct src_desc descs[5];

    desc_init(&descs[0], km_people, people);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], person_roles, 3);

    desc_init(&descs[1], km_firms, firms);
    descs[1].kind = LD_NODES;
    desc_labels(&descs[1], "Company", nullptr);
    descs[1].key_label = text_of("Company");
    desc_roles(&descs[1], firm_roles, 3);

    desc_init(&descs[2], km_knows, knows);
    descs[2].kind = LD_RELS;
    descs[2].type = text_of("KNOWS");
    descs[2].src_label = text_of("Person");
    descs[2].dst_label = text_of("Person");
    desc_roles(&descs[2], knows_roles, 3);

    desc_init(&descs[3], km_works, works);
    descs[3].kind = LD_RELS;
    descs[3].type = text_of("WORKS_AT");
    descs[3].src_label = text_of("Person");
    descs[3].dst_label = text_of("Company");
    desc_roles(&descs[3], works_roles, 4);

    desc_init(&descs[4], km_likes, likes);
    descs[4].kind = LD_RELS;
    descs[4].type = text_of("LIKES");
    descs[4].src_label = text_of("Company");
    descs[4].dst_label = text_of("Person");
    desc_roles(&descs[4], likes_roles, 3);

    static const uint32_t order[5] = {0, 1, 2, 3, 4};
    struct ld_result on = {0}, off = {0};
    CN_CHECK(load_list(descs, order, 5, "k_on", ld_test.b.ctx.account, &on) == CN_OK);
    CN_CHECK(keymap_last && !ordered_last);
    CN_CHECK(on.nodes_loaded == KM_PEOPLE + KM_FIRMS && on.rels_loaded == KM_KNOWS + KM_WORKS + KM_LIKES);

    // Every grant is refused from here on, so the key map is not built and the merges resolve the ends.
    deny_growth = true;
    const cn_status status = load_list(descs, order, 5, "k_off", ld_test.b.ctx.account, &off);
    CN_CHECK(status == CN_OK && !keymap_last);
    CN_CHECK(off.nodes_loaded == on.nodes_loaded && off.rels_loaded == on.rels_loaded);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found_on = false, found_off = false;
    const uint64_t graph_on = graph_of(txn, "k_on", &found_on), graph_off = graph_of(txn, "k_off", &found_off);
    CN_CHECK(found_on && found_off);
    static const uint16_t spaces[] = {FMT_KS_NODE, FMT_KS_LABEL, FMT_KS_NPROP, FMT_KS_OUT,
                                      FMT_KS_IN,   FMT_KS_RTYPE, FMT_KS_EPROP, FMT_KS_STATDELTA};
    for (uint32_t i = 0; i < sizeof spaces / sizeof spaces[0]; i++) {
        uint64_t hash_on = 0, rows_on = 0, hash_off = 0, rows_off = 0;
        CN_CHECK(digest_rows(txn, spaces[i], graph_on, &hash_on, &rows_on) == CN_OK);
        CN_CHECK(digest_rows(txn, spaces[i], graph_off, &hash_off, &rows_off) == CN_OK);
        CN_CHECK(rows_on > 0 && rows_on == rows_off && hash_on == hash_off);
    }
    CN_CHECK(stat_of(txn, graph_on, STAT_RELS, 0, 0) == KM_KNOWS + KM_WORKS + KM_LIKES);
    CN_CHECK(stat_of(txn, graph_off, STAT_RELS, 0, 0) == KM_KNOWS + KM_WORKS + KM_LIKES);
    CN_CHECK(stat_of(txn, graph_on, STAT_NODES, 0, 0) == KM_PEOPLE + KM_FIRMS);
    txn_rollback(txn);
}

static void missing_same(const char *persons, const char *rels, const char *end, int *failed)
{
    struct ld_result result = {0};
    CN_CHECK(load_full(persons, strlen(persons), rels, strlen(rels), "mon", 0, ld_test.b.ctx.account, &result) ==
             CN_ERR_CONSTRAINT);
    CN_CHECK(ld_test.b.ctx.error != nullptr);
    char on_message[256] = "";
    snprintf(on_message, sizeof on_message, "%s", ld_test.b.ctx.error->message);
    CN_CHECK(strstr(on_message, end) != nullptr);

    deny_growth = true;
    const cn_status off =
        load_full(persons, strlen(persons), rels, strlen(rels), "moff", 0, ld_test.b.ctx.account, &result);
    CN_CHECK(off == CN_ERR_CONSTRAINT);
    CN_CHECK(ld_test.b.ctx.error != nullptr && strcmp(ld_test.b.ctx.error->message, on_message) == 0);
}

/* Relationships to non-existing sources and targets: load fails with message of merges, same for key map and key map
 * refused, and graph does not show up. The string keys are not for the integer map, and their ends are missing after
 * some temp extents of rows. */
static void keymap_missing_body(void *, uint32_t, int *failed)
{
    missing_same("id,name,age\n1,Ann,34\n2,Bob,41\n", "src,dst,since\n1,2,2019\n1,9,2020\n8,2,2021\n",
                 "has no source node", failed);
    static const char ends[] = "p1,za,2020\np1,z,2020\np1,z,2021\np2,p1,2022\n";
    static const char sources[] = "p1,a,2020\nzb,p2,2021\nz,p2,2021\nz,p1,2021\n";
    size_t len = (size_t)snprintf(km_knows, sizeof km_knows, "src,dst,since\n");
    for (uint32_t i = 0; i < KM_KNOWS; i++)
        len += (size_t)snprintf(km_knows + len, sizeof km_knows - len, "p1,p2,2019\n");
    static const char persons[] = "id,name,age\np1,Ann,34\np2,Bob,41\n";
    snprintf(km_knows + len, sizeof km_knows - len, "%s", ends);
    missing_same(persons, km_knows, "has no target node", failed);
    snprintf(km_knows + len, sizeof km_knows - len, "%s", sources);
    missing_same(persons, km_knows, "has no source node", failed);

    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    graph_of(txn, "mon", &found);
    CN_CHECK(!found);
    graph_of(txn, "moff", &found);
    CN_CHECK(!found);
    txn_rollback(txn);
}

CN_TEST(u_ld_keymap_equal)
{
    run_fixture(failed, keymap_body);
}

CN_TEST(u_ld_keymap_missing_end)
{
    run_fixture(failed, keymap_missing_body);
}

enum : uint32_t { DUP_ROWS = 1000, DUP_SECOND = 50, DUP_DISTINCT = 800, DUP_DROPPED = 250, DUP_BYTES = 48 };
static char csv_dup_first[DUP_ROWS * DUP_BYTES + 64];
static char csv_dup_second[DUP_SECOND * DUP_BYTES + 64];
static size_t dup_first_len, dup_second_len;
static const char dup_knows[] = "src,dst,since\n1,2,2019\n5,1000,2020\n60,301,2021\n";
static const uint8_t dup_person_roles[3] = {LD_COL_KEY, LD_COL_PROPERTY, LD_COL_PROPERTY};
static const uint8_t dup_knows_roles[3] = {LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_PROPERTY};

/* The key of row r of source 0: keys 1 to 100 come three times each, at rows k - 1, k + 99 and k + 199, and keys 301 to
 * 1000 come once each. */
static uint32_t dup_key(uint32_t row)
{
    return row < 300 ? row % 100 + 1 : row + 1;
}

static void dup_texts(void)
{
    dup_first_len = (size_t)snprintf(csv_dup_first, sizeof csv_dup_first, "id,name,age\n");
    for (uint32_t r = 0; r < DUP_ROWS; r++)
        dup_first_len += (size_t)snprintf(csv_dup_first + dup_first_len, sizeof csv_dup_first - dup_first_len,
                                          "%u,s0-r%u,%u\n", dup_key(r), r, r);
    dup_second_len = (size_t)snprintf(csv_dup_second, sizeof csv_dup_second, "id,name,age\n");
    for (uint32_t k = 1; k <= DUP_SECOND; k++)
        dup_second_len += (size_t)snprintf(csv_dup_second + dup_second_len, sizeof csv_dup_second - dup_second_len,
                                           "%u,s1-k%u,%u\n", k, k, 1000 + k);
}

/* Source 0 and source 1 are Person sources, followed by the KNOWS source, in list order. */
static void dup_descs(struct src_desc *d)
{
    desc_init(&d[0], csv_dup_first, dup_first_len);
    d[0].kind = LD_NODES;
    desc_labels(&d[0], "Person", nullptr);
    d[0].key_label = text_of("Person");
    desc_roles(&d[0], dup_person_roles, 3);
    desc_init(&d[1], csv_dup_second, dup_second_len);
    d[1].kind = LD_NODES;
    desc_labels(&d[1], "Person", nullptr);
    d[1].key_label = text_of("Person");
    desc_roles(&d[1], dup_person_roles, 3);
    desc_init(&d[2], dup_knows, sizeof dup_knows - 1);
    d[2].kind = LD_RELS;
    d[2].type = text_of("KNOWS");
    d[2].src_label = text_of("Person");
    d[2].dst_label = text_of("Person");
    desc_roles(&d[2], dup_knows_roles, 3);
}

/* Runs the load of the descriptors, listed by order, into the graph named name with the duplicate policy. */
static cn_status policy_load(struct src_desc *descs, const uint32_t *order, uint32_t n, const char *name,
                             uint8_t policy, uint64_t instance_seq, struct ld_result *result)
{
    for (uint32_t i = 0; i < n; i++) descs[order[i]].memory.pos = 0;
    static struct list_load load;
    load = (struct list_load){.descs = descs, .order = order, .n = n};
    struct ld_spec job_spec = {
        .graph = text_of(name), .n_sources = n, .source = list_source, .ctx = &load, .duplicates = policy};
    return run_load(&job_spec, instance_seq, ld_test.b.ctx.account, result);
}

static bool node_is(struct txn *txn, uint64_t graph, uint64_t node, uint64_t name_prop, uint64_t age_prop,
                    const char *text, int64_t age)
{
    struct prop_read read;
    int64_t value = 0;
    return node_prop(txn, graph, node, name_prop, &read) && name_is(read.value, text) &&
           node_prop(txn, graph, node, age_prop, &read) && decode_int(read.value, &value) && value == age;
}

/* The kept rows of the policy load: keys 1 to 100 are nodes 0 to 99 and keys 301 to 1000 are nodes 100 to 799. With
 * first, key k keeps row k - 1 of source 0; with last, keys 1 to 50 keep source 1 and keys 51 to 100 keep row k + 199.
 */
static void dup_check(struct txn *txn, const char *name, bool last, int *failed)
{
    bool found = false;
    const uint64_t graph = graph_of(txn, name, &found);
    CN_CHECK(found);
    CN_CHECK(stat_of(txn, graph, STAT_NODES, 0, 0) == DUP_DISTINCT);
    const uint64_t name_prop = prop_id(txn, "name"), age_prop = prop_id(txn, "age"), since = prop_id(txn, "since");
    const uint64_t type = rel_type_id(txn);
    CN_CHECK(name_prop != 0 && age_prop != 0 && since != 0 && type != 0);
    if (!last) {
        CN_CHECK(node_is(txn, graph, 0, name_prop, age_prop, "s0-r0", 0));
        CN_CHECK(node_is(txn, graph, 49, name_prop, age_prop, "s0-r49", 49));
        CN_CHECK(node_is(txn, graph, 99, name_prop, age_prop, "s0-r99", 99));
        CN_CHECK(node_is(txn, graph, 100, name_prop, age_prop, "s0-r300", 300));
        CN_CHECK(node_is(txn, graph, 799, name_prop, age_prop, "s0-r999", 999));
    } else {
        CN_CHECK(node_is(txn, graph, 0, name_prop, age_prop, "s1-k1", 1001));
        CN_CHECK(node_is(txn, graph, 49, name_prop, age_prop, "s1-k50", 1050));
        CN_CHECK(node_is(txn, graph, 50, name_prop, age_prop, "s0-r250", 250));
        CN_CHECK(node_is(txn, graph, 99, name_prop, age_prop, "s0-r299", 299));
        CN_CHECK(node_is(txn, graph, 100, name_prop, age_prop, "s0-r300", 300));
        CN_CHECK(node_is(txn, graph, 799, name_prop, age_prop, "s0-r999", 999));
    }
    // The KNOWS rows name the keys 1-2, 5-1000 and 60-301. Each end is the kept node of its key.
    struct prop_read read;
    int64_t value = 0;
    CN_CHECK(rel_prop(txn, graph, 0, type, 1, 0, since, &read) && decode_int(read.value, &value) && value == 2019);
    CN_CHECK(rel_prop(txn, graph, 4, type, 799, 1, since, &read) && decode_int(read.value, &value) && value == 2020);
    CN_CHECK(rel_prop(txn, graph, 59, type, 100, 2, since, &read) && decode_int(read.value, &value) && value == 2021);
    uint8_t key[64];
    uint32_t key_len = 0;
    CN_CHECK(count_rows(txn, FMT_KS_OUT, graph, key, sizeof key, &key_len) == 3);
}

static void dup_run(uint8_t policy, const char *name, bool last, int *failed)
{
    dup_texts();
    static struct src_desc descs[3];
    dup_descs(descs);
    static const uint32_t order[3] = {0, 1, 2};
    struct ld_result result = {0};
    CN_CHECK(policy_load(descs, order, 3, name, policy, 0, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == DUP_DISTINCT && result.rels_loaded == 3 &&
             result.duplicates_dropped == DUP_DROPPED);
    CN_CHECK(result.rows_read ==
             result.nodes_loaded + result.rels_loaded + result.duplicates_dropped + result.rows_rejected);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    dup_check(txn, name, last, failed);
    txn_rollback(txn);
}

static void dup_first_body(void *, uint32_t, int *failed)
{
    dup_run(LD_DUP_FIRST, "f", false, failed);
}

static void dup_last_body(void *, uint32_t, int *failed)
{
    dup_run(LD_DUP_LAST, "l", true, failed);
}

/* The same input with the error policy: the load fails, and no graph is published. */
static void dup_error_body(void *, uint32_t, int *failed)
{
    dup_texts();
    static struct src_desc descs[3];
    dup_descs(descs);
    static const uint32_t order[3] = {0, 1, 2};
    struct ld_result result = {0};
    CN_CHECK(policy_load(descs, order, 3, "e", LD_DUP_ERROR, 0, &result) == CN_ERR_CONSTRAINT);
    CN_CHECK(ld_test.b.ctx.error != nullptr && strstr(ld_test.b.ctx.error->message, "duplicate key") != nullptr);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    graph_of(txn, "e", &found);
    CN_CHECK(!found);
    txn_rollback(txn);
}

/* A load into g, which holds the keys 1 to 1000 of append_first. Under first, a key that the graph holds keeps the
 * graph's node, and its load rows are dropped. The key 1001 keeps its first row. */
static void append_first_policy_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    static const char rows[] = "id,name,age\n1000,x,1\n1000,y,2\n1001,z,3\n1001,w,4\n";
    static struct src_desc descs[1];
    desc_init(&descs[0], rows, sizeof rows - 1);
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], dup_person_roles, 3);
    descs[0].kind = LD_NODES;
    static const uint32_t order[1] = {0};
    struct ld_result result = {0};
    CN_CHECK(policy_load(descs, order, 1, "g", LD_DUP_FIRST, ld_test.seq_next[FMT_SEQ_NODE], &result) == CN_OK);
    CN_CHECK(result.path == LD_PATH_APPEND && result.nodes_loaded == 1 && result.duplicates_dropped == 3);
    CN_CHECK(result.rows_read == 4 && result.rows_read == result.nodes_loaded + result.duplicates_dropped);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found && stat_of(txn, graph, STAT_NODES, 0, 0) == 1001);
    const uint64_t name_prop = prop_id(txn, "name"), age_prop = prop_id(txn, "age");
    CN_CHECK(name_prop != 0 && age_prop != 0);
    CN_CHECK(node_is(txn, graph, 999, name_prop, age_prop, "n1000", 10));
    CN_CHECK(node_is(txn, graph, 1000, name_prop, age_prop, "z", 3));
    txn_rollback(txn);
}

/* LAST against a key that the graph holds: the graph's node takes the last load row of its key, and the earlier rows
 * are dropped. The key 1001 keeps its last row as a new node. */
static void append_last_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    static const char rows[] = "id,name,age\n1000,x,1\n1000,y,2\n1001,z,3\n1001,w,4\n";
    static struct src_desc descs[1];
    desc_init(&descs[0], rows, sizeof rows - 1);
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], dup_person_roles, 3);
    descs[0].kind = LD_NODES;
    static const uint32_t order[1] = {0};
    struct ld_result result = {0};
    CN_CHECK(policy_load(descs, order, 1, "g", LD_DUP_LAST, ld_test.seq_next[FMT_SEQ_NODE], &result) == CN_OK);
    CN_CHECK(result.path == LD_PATH_APPEND && result.nodes_loaded == 2 && result.duplicates_dropped == 2);
    CN_CHECK(result.rows_read == 4 && result.rows_read == result.nodes_loaded + result.duplicates_dropped);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found && stat_of(txn, graph, STAT_NODES, 0, 0) == 1001);
    const uint64_t name_prop = prop_id(txn, "name"), age_prop = prop_id(txn, "age");
    CN_CHECK(node_is(txn, graph, 999, name_prop, age_prop, "y", 2));
    CN_CHECK(node_is(txn, graph, 1000, name_prop, age_prop, "w", 4));
    txn_rollback(txn);
}

/* A graph node a load row replaces keeps the labels it had, and the nodes the same load creates after it do not take
 * them: Old stays on one node. */
static void append_last_labels_body(void *, uint32_t, int *failed)
{
    append_first(failed);
    static const char *const texts[2] = {"id,name,age\n1000,x,1\n", "id,name,age\n0,a,1\n1000,y,2\n1001,b,3\n"};
    static const char *const added[2] = {"Old", "New"};
    for (uint32_t i = 0; i < 2; i++) {
        static struct src_desc d;
        desc_init(&d, texts[i], strlen(texts[i]));
        d.kind = LD_NODES;
        desc_labels(&d, "Person", added[i]);
        d.key_label = text_of("Person");
        desc_roles(&d, dup_person_roles, 3);
        static const uint32_t order[1] = {0};
        struct ld_result result = {0};
        CN_CHECK(policy_load(&d, order, 1, "g", LD_DUP_LAST, ld_test.seq_next[FMT_SEQ_NODE], &result) == CN_OK);
        CN_CHECK(result.path == LD_PATH_APPEND && result.nodes_loaded == (i == 0 ? 1 : 3));
    }
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found = false;
    uint64_t first_node = UINT64_MAX;
    const uint64_t graph = graph_of(txn, "g", &found);
    CN_CHECK(found && label_rows_of(txn, graph, label_id(txn, "Old"), &first_node) == 1 && first_node == 999);
    CN_CHECK(label_rows_of(txn, graph, label_id(txn, "New"), &first_node) == 3);
    txn_rollback(txn);
}

CN_TEST(u_ld_duplicates_policy)
{
    run_fixture(failed, dup_first_body);
    run_fixture(failed, dup_last_body);
    run_fixture(failed, dup_error_body);
    run_fixture(failed, append_first_policy_body);
    run_fixture(failed, append_last_body);
    run_fixture(failed, append_last_labels_body);
}

/* Rejected rows and missing ends. The persons have a row with too few fields. The relationships have one too, and four
 * ends that are missing or that point to a node which no source has. The load skips with a reject sink, once with the
 * key map on and once with it refused: the counts and the reject stream are the same, and the graph equals that of the
 * same data without the bad rows. */
struct collect_sink {
    char bytes[4096];
    size_t len;
};
static struct collect_sink collected;
static char reject_on_bytes[4096];
static size_t reject_on_len;
static const char rej_persons_dirty[] = "id,name,age\n1,Ann,34\n2,Bob,41\n3,Cy\n4,Dee,29\n6,Fay,50\n";
static const char rej_persons_clean[] = "id,name,age\n1,Ann,34\n2,Bob,41\n4,Dee,29\n6,Fay,50\n";
static const char rej_rels_dirty[] = "src,dst,since\n1,2,2019\n1,9,2020\n8,2,2021\n4,6\n6,1,2023\n9,8,2024\n";
static const char rej_rels_clean[] = "src,dst,since\n1,2,2019\n6,1,2023\n";

static cn_status collect_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct collect_sink *sink = ctx;
    if (sink->len + n > sizeof sink->bytes) return CN_ERR_INTERNAL;
    memcpy(sink->bytes + sink->len, src, n);
    sink->len += n;
    return CN_OK;
}

static cn_status collect_finish(void *, bool)
{
    return CN_OK;
}

static cn_status reject_load(const char *persons, size_t persons_len, const char *rels, size_t rels_len,
                             const char *name, struct io_sink *reject, uint64_t limit, uint8_t missing,
                             mem_account account, struct ld_result *result)
{
    static struct src_desc descs[2];
    desc_init(&descs[0], persons, persons_len);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "Person", nullptr);
    descs[0].key_label = text_of("Person");
    desc_roles(&descs[0], dup_person_roles, 3);
    desc_init(&descs[1], rels, rels_len);
    descs[1].kind = LD_RELS;
    descs[1].type = text_of("KNOWS");
    descs[1].src_label = text_of("Person");
    descs[1].dst_label = text_of("Person");
    desc_roles(&descs[1], dup_knows_roles, 3);
    static const uint32_t order[2] = {0, 1};
    static struct list_load load;
    load = (struct list_load){.descs = descs, .order = order, .n = 2};
    struct ld_spec job_spec = {.graph = text_of(name),
                               .n_sources = 2,
                               .source = list_source,
                               .ctx = &load,
                               .reject = reject,
                               .reject_limit = limit,
                               .missing = missing,
                               .on_error = IO_ON_ERROR_SKIP};
    return run_load(&job_spec, 0, account, result);
}

static bool reject_graph_found(const char *name)
{
    struct txn *txn = nullptr;
    bool found = false;
    if (read_begin(&txn) != CN_OK) return true;
    graph_of(txn, name, &found);
    txn_rollback(txn);
    return found;
}

static void reject_body(void *, uint32_t, int *failed)
{
    struct io_sink sink = {.write = collect_write, .finish = collect_finish, .ctx = &collected};
    struct ld_result on = {0}, clean = {0};
    collected.len = 0;
    CN_CHECK(reject_load(rej_persons_dirty, sizeof rej_persons_dirty - 1, rej_rels_dirty, sizeof rej_rels_dirty - 1,
                         "rej_on", &sink, UINT64_MAX, LD_MISSING_REJECT, ld_test.b.ctx.account, &on) == CN_OK);
    CN_CHECK(keymap_last);
    CN_CHECK(on.rows_read == 11 && on.rows_rejected == 5 && on.nodes_loaded == 4 && on.rels_loaded == 2);
    CN_CHECK(on.duplicates_dropped == 0);
    CN_CHECK(collected.len <= sizeof reject_on_bytes);
    memcpy(reject_on_bytes, collected.bytes, collected.len);
    reject_on_len = collected.len;
    CN_CHECK(reject_on_len > 0);
    const char *no_target = strstr(reject_on_bytes, "\"no target node\"");
    const char *no_source = strstr(reject_on_bytes, "\"no source node\"");
    CN_CHECK(no_target != nullptr && no_source != nullptr && no_target < no_source);
    CN_CHECK(strstr(no_source + 1, "\"no source node\"") != nullptr);
    // A record ends with its closing quote and a newline. A raw record may hold newlines of its own.
    size_t records = 0;
    for (size_t i = 0; i + 1 < reject_on_len; i++)
        records += reject_on_bytes[i] == '"' && reject_on_bytes[i + 1] == '\n';
    CN_CHECK(records == 5);

    // The same data without the bad rows: no rejects, and the graph has the same rows in every keyspace.
    CN_CHECK(reject_load(rej_persons_clean, sizeof rej_persons_clean - 1, rej_rels_clean, sizeof rej_rels_clean - 1,
                         "rej_clean", nullptr, UINT64_MAX, LD_MISSING_ERROR, ld_test.b.ctx.account, &clean) == CN_OK);
    CN_CHECK(clean.rows_rejected == 0 && clean.nodes_loaded == 4 && clean.rels_loaded == 2);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found_on = false, found_clean = false;
    const uint64_t graph_on = graph_of(txn, "rej_on", &found_on),
                   graph_clean = graph_of(txn, "rej_clean", &found_clean);
    CN_CHECK(found_on && found_clean);
    static const uint16_t spaces[] = {FMT_KS_NODE, FMT_KS_LABEL, FMT_KS_NPROP, FMT_KS_OUT,
                                      FMT_KS_IN,   FMT_KS_RTYPE, FMT_KS_EPROP, FMT_KS_STATDELTA};
    for (uint32_t i = 0; i < sizeof spaces / sizeof spaces[0]; i++) {
        uint64_t hash_on = 0, rows_on = 0, hash_clean = 0, rows_clean = 0;
        CN_CHECK(digest_rows(txn, spaces[i], graph_on, &hash_on, &rows_on) == CN_OK);
        CN_CHECK(digest_rows(txn, spaces[i], graph_clean, &hash_clean, &rows_clean) == CN_OK);
        CN_CHECK(rows_on > 0 && rows_on == rows_clean && hash_on == hash_clean);
    }
    txn_rollback(txn);
}

CN_TEST(u_ld_reject_rows)
{
    run_fixture(failed, reject_body);
}

static void reject_limit_body(void *, uint32_t, int *failed)
{
    struct io_sink sink = {.write = collect_write, .finish = collect_finish, .ctx = &collected};
    struct ld_result fail = {0}, nulled = {0};
    // Past the limit, the load fails and publishes nothing. At the limit it succeeds, and without a sink the rows are
    // counted.
    collected.len = 0;
    CN_CHECK(reject_load(rej_persons_dirty, sizeof rej_persons_dirty - 1, rej_rels_dirty, sizeof rej_rels_dirty - 1,
                         "rej_fail", &sink, 4, LD_MISSING_REJECT, ld_test.b.ctx.account, &fail) == CN_ERR_IMPORT_LIMIT);
    CN_CHECK(!reject_graph_found("rej_fail"));
    CN_CHECK(reject_load(rej_persons_dirty, sizeof rej_persons_dirty - 1, rej_rels_dirty, sizeof rej_rels_dirty - 1,
                         "rej_null", nullptr, 5, LD_MISSING_REJECT, ld_test.b.ctx.account, &nulled) == CN_OK);
    CN_CHECK(nulled.rows_rejected == 5 && nulled.rows_read == 11 && reject_graph_found("rej_null"));
}

CN_TEST(u_ld_reject_limit)
{
    run_fixture(failed, reject_limit_body);
}

/* The same policies at a size where the key map is refused: REJ_BIG persons, with too few fields in every 100th row,
 * and relationships in a chain, where every 97th row is too short and the ends at the bad persons are missing. */
enum : uint32_t { REJ_BIG = 1500, REJ_BIG_STEP = 100, REJ_BIG_ARITY = 97 };
static char rej_big_persons[REJ_BIG * 40], rej_big_persons_clean[REJ_BIG * 40];
static char rej_big_rels[REJ_BIG * 40], rej_big_rels_clean[REJ_BIG * 40];
static size_t rej_big_persons_len, rej_big_persons_clean_len, rej_big_rels_len, rej_big_rels_clean_len;
static uint64_t rej_big_nodes, rej_big_rels_ok, rej_big_rejected, rej_big_rows;

/* The kind of relationship i (from i to i + 1): 0 loaded, 1 missing source, 2 missing target, 3 too few fields. */
static uint32_t rej_big_kind(uint32_t i)
{
    if (i % REJ_BIG_ARITY == 0) return 3;
    if (i % REJ_BIG_STEP == 0) return 1;
    if ((i + 1) % REJ_BIG_STEP == 0) return 2;
    return 0;
}

static void rej_big_build(void)
{
    static const char persons_head[] = "id,name,age\n";
    static const char rels_head[] = "src,dst,since\n";
    memcpy(rej_big_persons, persons_head, sizeof persons_head - 1);
    memcpy(rej_big_persons_clean, persons_head, sizeof persons_head - 1);
    memcpy(rej_big_rels, rels_head, sizeof rels_head - 1);
    memcpy(rej_big_rels_clean, rels_head, sizeof rels_head - 1);
    rej_big_persons_len = rej_big_persons_clean_len = sizeof persons_head - 1;
    rej_big_rels_len = rej_big_rels_clean_len = sizeof rels_head - 1;
    rej_big_nodes = rej_big_rels_ok = rej_big_rejected = 0;
    rej_big_rows = REJ_BIG + (REJ_BIG - 1);
    for (uint32_t i = 1; i <= REJ_BIG; i++) {
        if (i % REJ_BIG_STEP == 0) {
            rej_big_persons_len += (size_t)snprintf(rej_big_persons + rej_big_persons_len,
                                                    sizeof rej_big_persons - rej_big_persons_len, "%u,Cy\n", i);
            rej_big_rejected++;
            continue;
        }
        const size_t n = (size_t)snprintf(rej_big_persons + rej_big_persons_len,
                                          sizeof rej_big_persons - rej_big_persons_len, "%u,p%u,%u\n", i, i, i % 90);
        rej_big_persons_len += n;
        rej_big_persons_clean_len +=
            (size_t)snprintf(rej_big_persons_clean + rej_big_persons_clean_len,
                             sizeof rej_big_persons_clean - rej_big_persons_clean_len, "%u,p%u,%u\n", i, i, i % 90);
        rej_big_nodes++;
    }
    for (uint32_t i = 1; i < REJ_BIG; i++) {
        const uint32_t kind = rej_big_kind(i);
        if (kind == 3) {
            rej_big_rels_len += (size_t)snprintf(rej_big_rels + rej_big_rels_len,
                                                 sizeof rej_big_rels - rej_big_rels_len, "%u,%u\n", i, i + 1);
            rej_big_rejected++;
            continue;
        }
        rej_big_rels_len += (size_t)snprintf(rej_big_rels + rej_big_rels_len, sizeof rej_big_rels - rej_big_rels_len,
                                             "%u,%u,2019\n", i, i + 1);
        if (kind != 0) {
            rej_big_rejected++;
            continue;
        }
        rej_big_rels_ok++;
        rej_big_rels_clean_len +=
            (size_t)snprintf(rej_big_rels_clean + rej_big_rels_clean_len,
                             sizeof rej_big_rels_clean - rej_big_rels_clean_len, "%u,%u,2019\n", i, i + 1);
    }
}

/* One record of a reject stream: its source, its row and its reason. */
struct rej_rec {
    uint32_t source;
    uint64_t row;
    char reason[32];
};
static struct rej_rec rej_got[REJ_BIG];
static const char rej_reason_fields[] = "fewer fields than columns";
static const char rej_reason_source[] = "no source node";
static const char rej_reason_target[] = "no target node";

/* The records of a reject stream, in order: "source,row,offset,\"reason\",\"raw\"\n", with the offset empty for a
 * missing end. Returns the count, or SIZE_MAX when a record does not parse. */
static size_t rej_parse(const char *bytes, size_t len, struct rej_rec *out, size_t cap)
{
    size_t n = 0, i = 0;
    while (i < len) {
        unsigned src = 0;
        unsigned long long row = 0;
        int used = 0;
        if (n == cap || sscanf(bytes + i, "%u,%llu,%n", &src, &row, &used) != 2 || used <= 0) return SIZE_MAX;
        i += (size_t)used;
        while (i < len && bytes[i] != '"') i++;
        i++;
        struct rej_rec *rec = &out[n++];
        rec->source = src;
        rec->row = row;
        size_t r = 0;
        for (; i < len && bytes[i] != '"'; i++)
            if (r + 1 < sizeof rec->reason) rec->reason[r++] = bytes[i];
        rec->reason[r] = '\0';
        // The closing quote of the reason, the comma and the opening quote of the raw bytes, which end at a quote and a
        // newline. A doubled quote inside them is one of their own.
        i += 3;
        while (i < len) {
            if (bytes[i] == '"' && i + 1 < len && bytes[i + 1] == '"') {
                i += 2;
                continue;
            }
            i++;
            if (bytes[i - 1] == '"') break;
        }
        i++;
    }
    return n;
}

/* The rejects of rej_big in input order: the persons first (source 0), then the relationships (source 1), each row
 * once, with those of the reader and those for missing ends in the order of their rows. REJ_ROW_BASE is the row of data
 * row 1. */
enum : uint32_t { REJ_ROW_BASE = 1 };
static bool rej_big_expect(const struct rej_rec *got, size_t n)
{
    size_t k = 0;
    for (uint32_t i = 1; i <= REJ_BIG; i++) {
        if (i % REJ_BIG_STEP != 0) continue;
        if (k >= n || got[k].source != 0 || got[k].row != i - 1 + REJ_ROW_BASE ||
            strcmp(got[k].reason, rej_reason_fields) != 0)
            return false;
        k++;
    }
    for (uint32_t i = 1; i < REJ_BIG; i++) {
        const uint32_t kind = rej_big_kind(i);
        if (kind == 0) continue;
        const char *reason = kind == 1 ? rej_reason_source : kind == 2 ? rej_reason_target : rej_reason_fields;
        if (k >= n || got[k].source != 1 || got[k].row != i - 1 + REJ_ROW_BASE || strcmp(got[k].reason, reason) != 0)
            return false;
        k++;
    }
    return k == n;
}

static void reject_big_body(void *, uint32_t, int *failed)
{
    rej_big_build();
    struct io_sink sink = {.write = collect_write, .finish = collect_finish, .ctx = &collected};
    struct ld_result on = {0}, off = {0}, clean = {0}, fail = {0};
    collected.len = 0;
    CN_CHECK(reject_load(rej_big_persons, rej_big_persons_len, rej_big_rels, rej_big_rels_len, "rb_on", &sink,
                         UINT64_MAX, LD_MISSING_REJECT, ld_test.b.ctx.account, &on) == CN_OK);
    CN_CHECK(keymap_last);
    CN_CHECK(on.rows_read == rej_big_rows && on.rows_rejected == rej_big_rejected);
    CN_CHECK(on.nodes_loaded == rej_big_nodes && on.rels_loaded == rej_big_rels_ok);
    CN_CHECK(collected.len <= sizeof reject_on_bytes);
    memcpy(reject_on_bytes, collected.bytes, collected.len);
    reject_on_len = collected.len;
    // The reader's rejects (too few fields) and the missing ends interleave in one relationship source. The stream is
    // in input order: sources in list order, and rows in their own order.
    CN_CHECK(rej_parse(reject_on_bytes, reject_on_len, rej_got, REJ_BIG) == rej_big_rejected);
    CN_CHECK(rej_big_expect(rej_got, rej_big_rejected));

    // With the key map refused: the same counts and the same reject stream.
    collected.len = 0;
    deny_growth = true;
    const cn_status status = reject_load(rej_big_persons, rej_big_persons_len, rej_big_rels, rej_big_rels_len, "rb_off",
                                         &sink, UINT64_MAX, LD_MISSING_REJECT, ld_test.b.ctx.account, &off);
    CN_CHECK(status == CN_OK && !keymap_last);
    CN_CHECK(off.rows_read == on.rows_read && off.rows_rejected == on.rows_rejected &&
             off.rels_loaded == on.rels_loaded);
    CN_CHECK(collected.len == reject_on_len && memcmp(collected.bytes, reject_on_bytes, reject_on_len) == 0);

    CN_CHECK(reject_load(rej_big_persons_clean, rej_big_persons_clean_len, rej_big_rels_clean, rej_big_rels_clean_len,
                         "rb_clean", nullptr, UINT64_MAX, LD_MISSING_ERROR, ld_test.b.ctx.account, &clean) == CN_OK);
    CN_CHECK(clean.rows_rejected == 0 && clean.nodes_loaded == rej_big_nodes && clean.rels_loaded == rej_big_rels_ok);
    struct txn *txn = nullptr;
    CN_CHECK(read_begin(&txn) == CN_OK);
    bool found_on = false, found_clean = false;
    const uint64_t graph_on = graph_of(txn, "rb_on", &found_on), graph_clean = graph_of(txn, "rb_clean", &found_clean);
    CN_CHECK(found_on && found_clean);
    static const uint16_t spaces[] = {FMT_KS_NODE, FMT_KS_LABEL, FMT_KS_NPROP, FMT_KS_OUT,
                                      FMT_KS_IN,   FMT_KS_RTYPE, FMT_KS_EPROP, FMT_KS_STATDELTA};
    for (uint32_t i = 0; i < sizeof spaces / sizeof spaces[0]; i++) {
        uint64_t hash_on = 0, rows_on = 0, hash_clean = 0, rows_clean = 0;
        CN_CHECK(digest_rows(txn, spaces[i], graph_on, &hash_on, &rows_on) == CN_OK);
        CN_CHECK(digest_rows(txn, spaces[i], graph_clean, &hash_clean, &rows_clean) == CN_OK);
        CN_CHECK(rows_on > 0 && rows_on == rows_clean && hash_on == hash_clean);
    }
    txn_rollback(txn);

    CN_CHECK(reject_load(rej_big_persons, rej_big_persons_len, rej_big_rels, rej_big_rels_len, "rb_fail", nullptr,
                         rej_big_rejected - 1, LD_MISSING_REJECT, ld_test.b.ctx.account, &fail) == CN_ERR_IMPORT_LIMIT);
    CN_CHECK(!reject_graph_found("rb_fail"));
}

CN_TEST(u_ld_reject_big)
{
    run_fixture(failed, reject_big_body);
}

static void key_types_body(void *, uint32_t, int *failed)
{
    static struct src_desc descs[2];
    const char *texts[] = {"id\n1\n2\n", "id\n2\nabc\n"};
    const uint32_t both[] = {0, 1};
    for (uint32_t i = 0; i < 2; i++) {
        desc_init(&descs[i], texts[i], strlen(texts[i]));
        descs[i].kind = LD_NODES;
        desc_labels(&descs[i], "A", nullptr);
        descs[i].key_label = text_of("A");
        desc_roles(&descs[i], (const uint8_t[]){LD_COL_KEY}, 1);
    }
    struct ld_result result = {0};
    CN_CHECK(load_list(descs, both, 2, "kt", ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);
    desc_init(&descs[1], "id\n2\n3\n", 7);
    descs[1].options.all_text = true;
    CN_CHECK(policy_load(descs, both, 2, "kt_first", LD_DUP_FIRST, 0, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 3 && result.duplicates_dropped == 1);
}

CN_TEST(u_ld_key_types_across_sources)
{
    run_fixture(failed, key_types_body);
}

static void rel_columns_body(void *, uint32_t, int *failed)
{
    static struct src_desc descs[2];
    static const char edges[] = "src,dst,w,w\n1,2,5,6\n";
    const uint32_t both[] = {0, 1};
    desc_init(&descs[0], "id\n1\n2\n3\n", 9);
    descs[0].kind = LD_NODES;
    desc_labels(&descs[0], "A", nullptr);
    descs[0].key_label = text_of("A");
    desc_roles(&descs[0], (const uint8_t[]){LD_COL_KEY}, 1);
    desc_init(&descs[1], edges, sizeof edges - 1);
    descs[1].kind = LD_RELS;
    descs[1].type = text_of("R");
    descs[1].src_label = descs[1].dst_label = text_of("A");
    desc_roles(&descs[1], (const uint8_t[]){LD_COL_SRC_KEY, LD_COL_DST_KEY, LD_COL_PROPERTY, LD_COL_PROPERTY}, 4);
    struct ld_result result = {0};
    CN_CHECK(load_list(descs, both, 2, "rr", ld_test.b.ctx.account, &result) == CN_ERR_ARGUMENT);
    CN_CHECK(strstr(ld_test.b.ctx.error->message, "name one property") != nullptr);
}

CN_TEST(u_ld_rel_columns_repeat)
{
    run_fixture(failed, rel_columns_body);
}

/* Key labels: a node labelled {A} and one labelled {A, B}, both of key label A, share the ID space of A, so the same
 * key in both is a duplicate. With distinct keys, an end (A, 1) matches the one node of key 1. Ends read as text are
 * cast to A's integer keys: '1' and '2' match, and an end 'x' that does not cast fails the load. */
static void key_label_body(void *, uint32_t, int *failed)
{
    static const char one_a[] = "id,name\n1,Ann\n";
    static const char one_ab[] = "id,name\n1,Bob\n";
    static const char two_ab[] = "id,name\n2,Bob\n";
    static const char rels[] = "src,dst\n1,2\n";
    static const uint8_t node_roles[2] = {LD_COL_KEY, LD_COL_PROPERTY};
    static const char bad_rels[] = "src,dst\nx,2\n";
    static const uint8_t rel_roles[2] = {LD_COL_SRC_KEY, LD_COL_DST_KEY};
    static struct src_desc descs[5];
    const char *texts[3] = {one_a, one_ab, two_ab};
    const size_t lens[3] = {sizeof one_a - 1, sizeof one_ab - 1, sizeof two_ab - 1};
    for (uint32_t i = 0; i < 3; i++) {
        desc_init(&descs[i], texts[i], lens[i]);
        descs[i].kind = LD_NODES;
        desc_labels(&descs[i], "A", i == 0 ? nullptr : "B");
        descs[i].key_label = text_of("A");
        desc_roles(&descs[i], node_roles, 2);
    }
    desc_init(&descs[3], rels, sizeof rels - 1);
    descs[3].kind = LD_RELS;
    descs[3].type = text_of("R");
    descs[3].src_label = text_of("A");
    descs[3].dst_label = text_of("A");
    descs[3].options.all_text = true;
    desc_roles(&descs[3], rel_roles, 2);
    desc_init(&descs[4], bad_rels, sizeof bad_rels - 1);
    descs[4].kind = LD_RELS;
    descs[4].type = text_of("R");
    descs[4].src_label = text_of("A");
    descs[4].dst_label = text_of("A");
    descs[4].options.all_text = true;
    desc_roles(&descs[4], rel_roles, 2);
    struct ld_result result = {0};
    static const uint32_t same_key[2] = {0, 1};
    CN_CHECK(load_list(descs, same_key, 2, "kl_dup", ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);
    static const uint32_t with_rel[3] = {0, 2, 3};
    CN_CHECK(load_list(descs, with_rel, 3, "kl_ok", ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.nodes_loaded == 2 && result.rels_loaded == 1 && result.rows_rejected == 0);
    struct txn *txn = nullptr;
    bool found = false;
    CN_CHECK(read_begin(&txn) == CN_OK);
    const uint64_t graph = graph_of(txn, "kl_ok", &found);
    CN_CHECK(found && stat_of(txn, graph, STAT_NODES, 0, 0) == 2);
    CN_CHECK(!(graph_of(txn, "kl_dup", &found), found));
    txn_rollback(txn);
    static const uint32_t bad_rel[3] = {0, 2, 4};
    CN_CHECK(load_list(descs, bad_rel, 3, "kl_bad", ld_test.b.ctx.account, &result) == CN_ERR_CONSTRAINT);
}

CN_TEST(u_ld_key_label)
{
    run_fixture(failed, key_label_body);
}

/* Points the graph name at instance in a transaction of its own, which is committed. */
static cn_status graph_point(const char *name, uint64_t instance)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    CN_TRY(txn_begin(ld_test.mgr, 0, nullptr, 1, &txn));
    cn_status status = txn_stmt_begin(txn, true, &stmt_no);
    if (status == CN_OK) status = store_stmt_open(txn, &ld_test.b.ctx);
    struct sch_wait_desc wait = {0};
    struct store_wstate wst = {0};
    const struct base_src src = base_src_slice(&(const cn_slice){(const uint8_t *)name, strlen(name)});
    while (status == CN_OK && (status = store_graph_replace(txn, &wst, &wait, &src, instance)) == CN_WAIT) {
        spin(&wait);
        status = CN_OK;
    }
    status = txn_stmt_end(txn, status);
    if (status == CN_OK) return txn_test_commit(&ld_test, txn);
    txn_rollback(txn);
    return status;
}

static bool fe_replaced;

/* After the load's snapshot, another transaction points the graph's name elsewhere and commits. */
static void replace_after_snapshot(void)
{
    fe_replaced = graph_point("fe", 960) == CN_OK;
}

/* A commit that changes the target graph after the load's snapshot fails the load at its first pass with
 * CN_ERR_CONFLICT, before its publish. With no such commit, the same load into an empty graph publishes. */
static void fail_early_body(void *, uint32_t, int *failed)
{
    static const char text[] = "id,name,age\n1,Ann,30\n2,Bob,40\n";
    struct ld_result result = {0};
    CN_CHECK(graph_point("fe", 950) == CN_OK);
    step_hook = replace_after_snapshot;
    const cn_status status = load_text(text, sizeof text - 1, "fe", 0, ld_test.b.ctx.account, &result);
    step_hook = nullptr;
    CN_CHECK(fe_replaced && status == CN_ERR_CONFLICT && phase_last == LD_PH_PARSE);
    struct txn *txn = nullptr;
    bool found = false;
    CN_CHECK(read_begin(&txn) == CN_OK);
    CN_CHECK(graph_of(txn, "fe", &found) == 960 && found);
    txn_rollback(txn);

    CN_CHECK(graph_point("fe2", 970) == CN_OK);
    CN_CHECK(load_text(text, sizeof text - 1, "fe2", 0, ld_test.b.ctx.account, &result) == CN_OK);
    CN_CHECK(result.path == LD_PATH_FAST && result.nodes_loaded == 2);
}

CN_TEST(u_ld_fail_early)
{
    run_fixture(failed, fail_early_body);
}
