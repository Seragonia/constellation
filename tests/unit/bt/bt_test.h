/* Helpers for the fixture tests. The sm fixture has a meta tree with a sm, a temp space, and a statement account,
 * the edits are run whole, the releases are done by bt_meta_release_from, and the keys and values are functions of
 * an id. */
#ifndef CN_BT_TEST_H
#define CN_BT_TEST_H

#include "bt.h"
#include "sm_test.h"
#include "tmp.h"

enum : uint32_t { BT_TEST_SLABS = 64, BT_TEST_KEY_MAX = 512 };

struct bt_test {
    struct sm_test s;
    struct bt_meta meta;
    struct sch_wait_desc wait;
    mem_account account;
    struct base_error error;
    struct run_ctx ctx;
    struct buf_test_file temp_file;
    struct tmp_space *temp;
    uint64_t next_owner;
};

static inline buf_pool *bt_test_pool(struct bt_test *fixture)
{
    return fixture->s.base.pool;
}

/* A new database at epoch 1 with an empty meta tree. A temp_max_bytes of 0 means the largest temp file. */
static inline cn_status bt_test_start(struct bt_test *fixture, uint32_t n_workers, uint64_t temp_max_bytes)
{
    CN_TRY(sm_test_start(&fixture->s, n_workers, 0));
    fixture->meta = (struct bt_meta){0};
    fixture->temp = nullptr;
    fixture->temp_file = (struct buf_test_file){0};
    fixture->next_owner = 1;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_meta_init(&fixture->meta, fixture->s.sm, &empty, 0);
    CN_TRY(mem_account_open(fixture->s.base.runtime, BT_TEST_SLABS, BT_TEST_SLABS, &fixture->account));
    char path[CN_TEST_PATH] = "C:\\fixture.tmp";
#ifndef BUF_TEST_SIM
    cn_test_cwd(path, sizeof path);
    size_t len = strlen(path);
    snprintf(path + len, CN_TEST_PATH - len, "/bt_%lu.tmp", cn_test_pid());
#endif
    CN_TRY(os_file_open(path, OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &fixture->temp_file.file, nullptr));
    CN_TRY(tmp_space_open(fixture->s.base.runtime, fixture->account, fixture->s.base.sch, fixture->s.base.pool,
                          fixture->temp_file.file, temp_max_bytes, &fixture->temp));
    fixture->ctx = (struct run_ctx){.runtime = fixture->s.base.runtime,
                                    .account = fixture->account,
                                    .temp = fixture->temp,
                                    .pool = fixture->s.base.pool,
                                    .error = &fixture->error};
    return CN_OK;
}

static void bt_test_close_body(void *arg, uint32_t, int *)
{
    struct bt_test *fixture = arg;
    tmp_space_close(fixture->temp);
    fixture->temp = nullptr;
}

static inline void bt_test_stop(struct bt_test *fixture)
{
    if (fixture->temp != nullptr) (void)buf_test_run(&fixture->s.base, 1, bt_test_close_body, fixture);
    if (fixture->temp_file.file != nullptr) os_file_close(fixture->temp_file.file);
    fixture->temp_file.file = nullptr;
    if (fixture->account != 0) mem_account_close(fixture->s.base.runtime, fixture->account);
    fixture->account = 0;
    sm_test_stop(&fixture->s);
}

/* Worker: an edit of ops operations on tree, with its flushes. */
static inline cn_status bt_test_begin(struct bt_test *fixture, struct sm_edit *edit, const bt_tree *tree, uint32_t ops)
{
    memset(edit, 0, sizeof *edit);
    CN_TRY(sch_edit_begin(fixture->s.base.sch, &fixture->s.gate, &fixture->wait));
    uint32_t pages =
        ops * bt_op_pages(tree, fixture->s.sm) + (ops + 2) * bt_op_pages(&fixture->meta.tree, fixture->s.sm);
    cn_status status = sm_reserve_pages(fixture->s.sm, edit, pages, SM_ORDINARY);
    if (status != CN_OK) sch_edit_end(fixture->s.base.sch, &fixture->s.gate);
    return status;
}

static inline cn_status bt_test_end(struct bt_test *fixture, struct sm_edit *edit, cn_status status)
{
    if (status == CN_OK || status == CN_EOF) {
        cn_status flushed = bt_meta_flush_frees(&fixture->meta, fixture->s.sm, edit);
        if (flushed != CN_OK) status = flushed;
    }
    sm_unreserve_pages(fixture->s.sm, edit);
    sch_edit_end(fixture->s.base.sch, &fixture->s.gate);
    return status;
}

static inline cn_status bt_test_put(struct bt_test *fixture, bt_tree *tree, cn_slice key, cn_slice val, uint32_t flags)
{
    struct sm_edit *edit = &fixture->s.edit;
    CN_TRY(bt_test_begin(fixture, edit, tree, 1));
    return bt_test_end(fixture, edit,
                       bt_put(bt_test_pool(fixture), fixture->s.sm, edit, tree, key, val, flags, nullptr));
}

static inline cn_status bt_test_del(struct bt_test *fixture, bt_tree *tree, cn_slice key)
{
    struct sm_edit *edit = &fixture->s.edit;
    CN_TRY(bt_test_begin(fixture, edit, tree, 1));
    return bt_test_end(fixture, edit, bt_del(bt_test_pool(fixture), fixture->s.sm, edit, tree, key, nullptr));
}

/* A simulated root publication: both root slots then hold epochs up to the previous one. */
static inline void bt_test_publish(struct bt_test *fixture)
{
    buf_epoch_advance(bt_test_pool(fixture), fixture->s.file.slot);
}

/* Releases every freed row that both root slots allow, with no view, step after step for as long as a step changes
 * something. */
static inline cn_status bt_test_release(struct bt_test *fixture)
{
    uint64_t epoch = buf_epoch(bt_test_pool(fixture), fixture->s.file.slot);
    if (epoch < 3) return CN_OK;
    for (uint64_t rows = UINT64_MAX, free_pages = 0;
         rows != bt_meta_freed_rows(&fixture->meta) || free_pages != fixture->s.sm->free_pages;) {
        rows = bt_meta_freed_rows(&fixture->meta);
        free_pages = fixture->s.sm->free_pages;
        CN_TRY(bt_meta_release_from(&fixture->meta, fixture->s.sm, &fixture->s.edit, epoch - 2, nullptr, 0, 64,
                                    &(struct bt_release_pos){0}, &fixture->wait));
    }
    return CN_OK;
}

/* The KS_FREED rows of meta, and the large values among them. */
static inline cn_status bt_test_freed(struct bt_test *fixture, uint64_t *rows, uint64_t *lobs)
{
    static bt_cursor cur;
    *rows = *lobs = 0;
    const uint8_t tag[2] = {0x80, 0x04};
    cn_status status =
        bt_seek(&cur, bt_test_pool(fixture), fixture->s.sm, &fixture->meta.tree, (cn_slice){tag, 2}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        CN_TRY(bt_entry(&cur, &key, &val, &lob));
        if (key.len < 2 || memcmp(key.ptr, tag, 2) != 0) break;
        (*rows)++;
        *lobs += val.ptr[0] == FMT_FREED_LOB;
    }
    bt_cursor_close(&cur);
    return status == CN_EOF || status == CN_OK ? CN_OK : status;
}

/* The rows of meta under a two-byte tag and an eight-byte owner, or under only the tag when owner is 0. */
static inline uint64_t bt_test_rows(struct bt_test *fixture, uint16_t tag, uint64_t owner)
{
    static bt_cursor cur;
    uint8_t prefix[10] = {(uint8_t)(tag >> 8), (uint8_t)tag};
    for (uint32_t i = 0; i < 8; i++) prefix[2 + i] = (uint8_t)(owner >> (56 - 8 * i));
    cn_slice scope = {prefix, owner == 0 ? 2u : 10u};
    uint64_t n = 0;
    cn_status status = bt_seek(&cur, bt_test_pool(fixture), fixture->s.sm, &fixture->meta.tree, scope, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice key, val;
        bool lob = false;
        if (bt_entry(&cur, &key, &val, &lob) != CN_OK || key.len < scope.len ||
            memcmp(key.ptr, scope.ptr, scope.len) != 0)
            break;
        n++;
    }
    bt_cursor_close(&cur);
    return n;
}

/* Publishes owner in an edit of its own, then retires its rows. */
static inline cn_status bt_test_publish_owner(struct bt_test *fixture, uint64_t owner)
{
    struct sm_edit *edit = &fixture->s.edit;
    CN_TRY(bt_test_begin(fixture, edit, &fixture->meta.tree, 1));
    CN_TRY(bt_test_end(fixture, edit, bt_meta_publish(&fixture->meta, fixture->s.sm, edit, owner)));
    for (bool done = false; !done;)
        CN_TRY(bt_meta_retire_step(&fixture->meta, fixture->s.sm, edit, owner, 16, &fixture->wait, &done));
    return CN_OK;
}

static inline uint64_t bt_test_rand(uint64_t *state)
{
    *state = *state * 6364136223846793005ull + 1442695040888963407ull;
    return *state >> 33;
}

/* Keys that sort like their ids: the id in big-endian after a shared prefix of prefix bytes, then pad bytes. */
static inline cn_slice bt_test_key(uint8_t *buf, uint64_t id, uint32_t prefix, uint32_t pad)
{
    memset(buf, 'P', prefix);
    for (uint32_t i = 0; i < 8; i++) buf[prefix + i] = (uint8_t)(id >> (56 - 8 * i));
    for (uint32_t i = 0; i < pad; i++) buf[prefix + 8 + i] = (uint8_t)(id * 31 + i);
    return (cn_slice){buf, prefix + 8 + pad};
}

static inline cn_slice bt_test_val(uint8_t *buf, uint64_t id, uint64_t seed, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) buf[i] = (uint8_t)(id * 7 + seed * 13 + i);
    return (cn_slice){buf, len};
}

static inline bool bt_test_pref_eq(fmt_pref lhs, fmt_pref rhs)
{
    return lhs.page_id == rhs.page_id && lhs.write_gen == rhs.write_gen;
}

static inline uint64_t bt_test_owner(struct bt_test *fixture)
{
    return fixture->next_owner++;
}

#endif
