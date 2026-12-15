#include <stdlib.h>
#include <string.h>

#include "sch.h"
#include "store_internal.h"

/* What a change keeps across CN_WAIT: its progress and what it read and took before its first install. */
struct wstate {
    uint32_t done;     /* steps completed */
    uint32_t appended; /* redo records appended */
    bool started;
    bool flag;
    uint8_t pad[6];
    uint64_t v[27];
    uint64_t catalog; /* the graph's KS_CATALOG id, checked last; 0 outside a graph */
    uint64_t options; /* the graph descriptor's options */
};
static_assert(sizeof(struct wstate) <= STORE_WSTATE_BYTES);

/* One step of a change: an install, or a group check of the other side of a conflict rule. */
struct step {
    struct store_key key;
    uint8_t rec;  /* FMT_REC_PUT, DEL, ADD; CHECK_GROUP, CHECK_NODE, or CHECK_UNIQUE or CHECK_PARENT (add: the group's
                     length) */
    uint8_t flag; /* FMT_DELTA_ */
    uint16_t len;
    int64_t add;
    uint64_t labels; /* CHECK_NODE: the label set the writer sees, add whether the type has endpoint rules */
    bool lob;        /* val holds the large value's fmt_lob; loc and owner are its */
    uint64_t owner;
    lob_loc loc;
    uint8_t val[STORE_DVAL_MAX]; /* the flag, then the value */
};

enum : uint8_t {
    CHECK_GROUP = 0,
    CHECK_CATALOG = 0xFB,
    CHECK_PARENT = 0xFC,
    CHECK_UNIQUE = 0xFD,
    SKIP = 0xFE,
    CHECK_NODE = 0xFF
};

/* In the worker's decode scratch slab, taken after the change's point reads. */
struct scratch {
    struct step step;
    struct sm_edit edit;
    bt_cursor cur;
    struct txn_group_pos pos;
};
static_assert(sizeof(struct scratch) <= MEM_SLAB_BYTES);

static struct scratch *scratch_of(const struct txn *txn)
{
    CN_ASSERT(sch_on_worker());
    return sch_worker_scratch(txn_env(txn)->sch, 1).ptr;
}

static void step_value(struct step *step, uint8_t rec, uint8_t flag, const uint8_t *val, uint32_t len)
{
    step->rec = rec;
    step->flag = flag;
    step->val[0] = flag;
    if (len != 0) memcpy(step->val + 1, val, len);
    step->len = (uint16_t)(1 + len);
}

static void step_put(struct step *step, const uint8_t *val, uint32_t len)
{
    // A log PUT carries at least one byte, so a keyspace without a value stores a null in the delta and the log alike.
    static const uint8_t null_value[1] = {FMT_TAG_NULL};
    if (len == 0) val = null_value, len = 1;
    step_value(step, FMT_REC_PUT, FMT_DELTA_VALUE, val, len);
}

static void step_del(struct step *step)
{
    step_value(step, FMT_REC_DEL, FMT_DELTA_TOMBSTONE, nullptr, 0);
}

static void step_add(struct step *step, int64_t add)
{
    uint8_t bytes[8];
    for (uint32_t i = 0; i < 8; i++) bytes[i] = (uint8_t)((uint64_t)add >> (8 * i));
    step_value(step, FMT_REC_ADD, FMT_DELTA_INCREMENT, bytes, 8);
    step->add = add;
}

static void step_check(struct step *step)
{
    step->rec = CHECK_GROUP;
}

/* A step that writes nothing, so a change's step count stays a function of what it read. */
static void step_skip(struct step *step)
{
    step->rec = SKIP;
}

/* The end-node check of a relationship insert (07-mvcc.md): another writer's version of the node record conflicts
 * when it deletes the node, or carries other labels while the type has endpoint rules; one that changes only the
 * property set cannot break a rule. */
static cn_status node_check(struct txn *txn, struct scratch *scr)
{
    const struct txn_env *env = txn_env(txn);
    const cn_slice prefix = store_key_slice(&scr->step.key);
    const uint64_t own = txn_id(txn);
    cn_status status = bt_group_first(&scr->cur, env->pool, env->sm, txn_view(txn)->delta, prefix);
    for (; status == CN_OK; status = bt_group_next(&scr->cur, prefix)) {
        cn_slice key, val, logical;
        bool lob = false;
        uint64_t writer = 0;
        uint32_t stmt = 0;
        status = bt_entry(&scr->cur, &key, &val, &lob);
        if (status != CN_OK) break;
        if (!store_suffix_split(key, &logical, &writer, &stmt) || val.len == 0 || lob) return CN_ERR_CORRUPT_PAGE;
        if (writer == own) continue;
        const bool tomb = val.ptr[0] == FMT_DELTA_TOMBSTONE;
        struct fmt_node_row row = {0};
        base_cursor cur = {val.ptr + 1, val.ptr + val.len};
        if (!tomb && (val.ptr[0] != FMT_DELTA_VALUE || !fmt_node_row_decode(&cur, &row))) return CN_ERR_CORRUPT_PAGE;
        if (!tomb && (scr->step.add == 0 || row.label_set == scr->step.labels)) continue;
        struct txn_status tstat;
        status = txn_status_get(txn, writer, true, &tstat);
        if (status != CN_OK) break;
        if (tstat.state == TXN_ACTIVE || tstat.state == TXN_COMMITTING ||
            (tstat.state == TXN_COMMITTED && tstat.csn > txn_snapshot(txn))) {
            txn_conflict_note(txn, FMT_KS_NODE, writer);
            return CN_ERR_CONFLICT;
        }
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status group_check(struct txn *txn, struct scratch *scr);

_Thread_local uint32_t store_test_install_waits;

/* Runs step idx, built in scr->step, from where state says it stopped. A step is appended once, then installed or
 * checked inside one edit under its key's guard; a miss releases everything, reads the page and runs the step again. */
static cn_status step_run(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait, struct scratch *scr,
                          uint32_t idx)
{
    const struct txn_env *env = txn_env(txn);
    struct txn_mgr *mgr = ((struct store *)env->store)->mgr;
    struct step *step = &scr->step;
    if (step->rec == SKIP) {
        if (state->appended == idx) state->appended = idx + 1;
        state->done = idx + 1;
        return CN_OK;
    }
    const cn_slice key = store_key_slice(&step->key);
    const bool sum = step->rec == FMT_REC_ADD;
    const bool check = step->rec == CHECK_GROUP || step->rec == CHECK_NODE || step->rec == CHECK_UNIQUE ||
                       step->rec == CHECK_PARENT || step->rec == CHECK_CATALOG;
    // The catalog check of every write takes no guard, or every writer of a graph would take turns on one key.
    const bool guarded = !sum && step->rec != CHECK_CATALOG;
    if (!check && state->appended == idx) {
        cn_slice value = step->rec == FMT_REC_PUT ? (cn_slice){step->val + 1, step->len - 1u} : (cn_slice){nullptr, 0};
        if (step->lob) value = (cn_slice){(const uint8_t *)&step->loc, sizeof step->loc};
        CN_TRY(txn_redo_append(txn, step->rec, key, value, step->lob, step->add));
        // Its publication raises the catalog version, so no cached entry of the old version is read again.
        if (key.ptr[0] == FMT_KS_CATALOG >> 8 && key.ptr[1] == (FMT_KS_CATALOG & 0xFF)) txn_catalog_set(txn);
        state->appended = idx + 1;
        if (store_test_install_waits != 0 && wait != nullptr) {
            static _Atomic uint32_t ready = 1;
            *wait = (struct sch_wait_desc){.word = &ready, .value = 0};
            store_test_install_waits++;
            return CN_WAIT;
        }
    }
    memset(&scr->pos, 0, sizeof scr->pos);
    for (;;) {
        CN_TRY(sch_edit_begin(env->sch, env->gate, wait));
        memset(&scr->edit, 0, sizeof scr->edit);
        bt_tree *delta = txn_view(txn)->delta;
        const uint32_t pages = bt_op_pages(delta, env->sm) + (step->lob ? bt_op_pages(&env->meta->tree, env->sm) : 0u);
        cn_status status = check ? CN_OK : sm_reserve_pages(env->sm, &scr->edit, pages, SM_ORDINARY);
        if (status == CN_OK) {
            if (guarded) txn_key_guard(mgr, key);
            if (step->rec == CHECK_NODE)
                status = node_check(txn, scr);
            else if (step->rec == CHECK_UNIQUE || step->rec == CHECK_PARENT)
                status = group_check(txn, scr);
            else if (step->rec == CHECK_GROUP || step->rec == CHECK_CATALOG)
                status = txn_group_check(txn, &scr->cur, key, TXN_CHECK_OTHERS, &scr->pos);
            else
                status = txn_install(txn, &scr->edit, &scr->cur, key, (cn_slice){step->val, step->len},
                                     (sum ? BT_PUT_ADD : BT_PUT_UPSERT) | (step->lob ? BT_PUT_LOB : 0u));
            if (guarded) txn_key_unguard(mgr, key);
            // The installed entry owns the large value from this edit on.
            if (status == CN_OK && step->lob) status = bt_meta_publish(env->meta, env->sm, &scr->edit, step->owner);
            if (status == CN_OK && sm_pending_count(&scr->edit) != 0)
                status = bt_meta_flush_frees(env->meta, env->sm, &scr->edit);
        }
        if (!check) sm_unreserve_pages(env->sm, &scr->edit);
        sch_edit_end(env->sch, env->gate);
        if (status != CN_MISS) {
            bt_cursor_close(&scr->cur);
            CN_TRY(status);
            state->done = idx + 1;
            return CN_OK;
        }
        CN_TRY(txn_miss_wait(txn, &scr->cur));
    }
}

typedef cn_status step_fn(const struct txn *txn, const struct wstate *state, const void *arg, uint32_t idx,
                          struct step *step);

/* Steps state->done to n - 1 of a change. */
static cn_status run(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait, step_fn *build, const void *arg,
                     uint32_t n)
{
    struct scratch *scr = scratch_of(txn);
    // Every write into a graph then checks its catalog entry: a drop, clear or reload conflicts with it (07-mvcc.md).
    const uint32_t total = n + (state->catalog != 0 ? 1u : 0u);
    for (uint32_t i = state->done; i < total; i++) {
        scr->step.key.len = 0;
        scr->step.add = 0;
        scr->step.labels = 0;
        scr->step.lob = false;
        if (i < n) {
            CN_TRY(build(txn, state, arg, i, &scr->step));
        } else {
            store_key_tag(&scr->step.key, FMT_KS_CATALOG);
            store_key_u8(&scr->step.key, CAT_GRAPH);
            store_key_u64(&scr->step.key, state->catalog);
            scr->step.rec = CHECK_CATALOG;
        }
        CN_TRY(step_run(txn, state, wait, scr, i));
    }
    return CN_OK;
}

static void stat_key(struct store_key *key, uint64_t graph, uint8_t stat, uint64_t first, uint64_t second)
{
    store_key_tag(key, FMT_KS_STATDELTA);
    store_key_u64(key, graph);
    store_key_u8(key, stat);
    store_key_u64(key, first);
    store_key_u64(key, second);
    store_key_u64(key, 0);
}

/* The graph instance's catalog id from its KS_GRAPHS row (g 0) and its descriptor's options, into state. */
static cn_status graph_start(struct txn *txn, struct wstate *state, uint64_t graph)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_GRAPHS, (const uint64_t[]){graph, 0}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_TRY(store_point_read(txn, FMT_KS_GRAPHS, graph, 0, store_key_slice(&key), val, &len, &lob, &found));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    struct fmt_graphs_row row;
    base_cursor cur = {val, val + len};
    if (lob || !fmt_graphs_row_decode(&cur, &row) || cur.p != cur.end || row.catalog_id == 0)
        return CN_ERR_CORRUPT_PAGE;
    struct cat_entry entry;
    CN_TRY(store_catalog_get(txn, CAT_GRAPH, row.catalog_id, &entry));
    if (entry.len < STORE_GRAPH_DESC_BYTES) return CN_ERR_CORRUPT_PAGE;
    state->catalog = row.catalog_id;
    state->options |= base_le64(entry.body + 16);
    return CN_OK;
}

/* ---- generic installs ---- */

/* A temp large value copied into a database one under a fresh staging owner, published by the install of its entry. */
static cn_status stmt_lob_write(const struct txn *txn, struct sch_wait_desc *wait, struct store_stmt *stmt,
                                const val_ref *value)
{
    const struct txn_env *env = txn_env(txn);
    struct store_dict_lob *lob = &stmt->lob;
    lob_loc src;
    memcpy(&src, value->u.raw, sizeof src);
    if (!lob->writer.started && lob->pos == 0) {
        lob->owner = txn_counter_next(((struct store *)env->store)->mgr, FMT_SEQ_STAGING_OWNER);
        const struct lob_target target = {.ctx = stmt->ctx, .meta = env->meta, .sm = env->sm, .owner = lob->owner};
        CN_TRY(lob_write_begin(&lob->writer, &target, src.lob.inner_tag));
    }
    uint8_t chunk[1024];
    cn_status status = CN_OK;
    while (status == CN_OK && lob->pos < src.lob.len) {
        // A write that waited is given the same bytes again.
        uint32_t n = 0;
        status = lob_read(env->pool, nullptr, &src, lob->pos, chunk, sizeof chunk, &n);
        if (status == CN_OK) status = lob_write(&lob->writer, (cn_slice){chunk, n});
        if (status == CN_OK) lob->pos += n;
    }
    if (status == CN_OK) status = lob_write_end(&lob->writer, &lob->loc);
    if (status == CN_WAIT) {
        *wait = lob->writer.wait;
        return CN_WAIT;
    }
    if (status != CN_OK) {
        lob_write_abort(&lob->writer);
        return status;
    }
    lob->ended = true;
    return CN_OK;
}

/* A put of the large value lob holds. */
static void step_lob(struct step *step, const struct store_dict_lob *lob)
{
    uint8_t ref[STORE_DVAL_MAX];
    base_wcursor out = {ref, ref + sizeof ref};
    CN_ASSERT(fmt_lob_encode(&lob->loc.lob, &out));
    step_value(step, FMT_REC_PUT, FMT_DELTA_VALUE, ref, (uint32_t)(out.p - ref));
    step->lob = true;
    step->owner = lob->owner;
    step->loc = lob->loc;
}

struct one {
    cn_slice key;
    const uint8_t *val;
    uint32_t len;
    uint8_t kind; /* 0 put, 1 del, 2 add */
    int64_t add;
    const struct store_dict_lob *lob; /* a put of a large value: its database copy */
    cn_slice record, record_val;      /* KS_PMETA: the owner's record key, put back unchanged */
};

static cn_status one_step(const struct txn *, const struct wstate *, const void *arg, uint32_t idx, struct step *step)
{
    const struct one *one = arg;
    if (idx == 1) {
        store_key_bytes(&step->key, one->record);
        step_put(step, one->record_val.ptr, (uint32_t)one->record_val.len);
        return CN_OK;
    }
    store_key_bytes(&step->key, one->key);
    if (one->kind == 0 && one->lob != nullptr) step_lob(step, one->lob);
    if (one->kind == 0 && one->lob == nullptr) step_put(step, one->val, one->len);
    if (one->kind == 1) step_del(step);
    if (one->kind == 2) step_add(step, one->add);
    return CN_OK;
}

struct buf_sink {
    struct val_sink sink;
    uint8_t *p;
    uint32_t len, cap;
};

static cn_status buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct buf_sink *buf = (struct buf_sink *)sink;
    if (n > buf->cap - buf->len) return CN_ERR_UNSUPPORTED;
    memcpy(buf->p + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

static cn_status key_ok(cn_slice key, bool sum)
{
    if (key.len < 2 || key.len > FMT_KEY_MAX) return CN_ERR_ARGUMENT;
    const struct fmt_keyspace_info *info = fmt_keyspace((uint16_t)(key.ptr[0] << 8 | key.ptr[1]));
    // KS_PMETA goes through store_pmeta_put, which also writes the owner's record.
    if (info == nullptr || info->ks_class != FMT_KS_CLASS_D || info->merge_sum != sum || info->tag == FMT_KS_PMETA)
        return CN_ERR_ARGUMENT;
    return key.len >= store_base_prefix(info->tag) ? CN_OK : CN_ERR_ARGUMENT;
}

static cn_status one_run(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, struct one *one,
                         const val_ref *large)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    struct store_stmt *stmt = *txn_stmt_state(txn);
    // The large value's copy is written with the statement's account and kept in its state across waits.
    if (large != nullptr && stmt == nullptr) return CN_ERR_MISUSE;
    if (!state->started) {
        if (large != nullptr) {
            lob_write_abort(&stmt->lob.writer);
            memset(&stmt->lob, 0, sizeof stmt->lob);
        }
        // Keyspaces led by a graph belong to that graph instance.
        if (store_base_prefix((uint16_t)(one->key.ptr[0] << 8 | one->key.ptr[1])) >= 10) {
            uint64_t graph = 0;
            for (uint32_t i = 2; i < 10; i++) graph = graph << 8 | one->key.ptr[i];
            CN_TRY(graph_start(txn, state, graph));
        }
        state->started = true;
    }
    if (large != nullptr) {
        if (!stmt->lob.ended) CN_TRY(stmt_lob_write(txn, wait, stmt, large));
        one->lob = &stmt->lob;
    }
    return run(txn, state, wait, one_step, one, one->record.len != 0 ? 2u : 1u);
}

cn_status store_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, cn_slice logical_key,
                    const val_ref *value)
{
    CN_TRY(key_ok(logical_key, false));
    uint8_t val[FMT_INLINE_VALUE_MAX];
    struct buf_sink buf = {{buf_write}, val, 0, sizeof val};
    const bool large = value->tag == FMT_TAG_LOB_REF;
    if (!large) CN_TRY(val_encode(value, &buf.sink));
    struct one one = {.key = logical_key, .val = val, .len = buf.len};
    return one_run(txn, wst, wait, &one, large ? value : nullptr);
}

cn_status store_put_raw(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, cn_slice logical_key,
                        cn_slice bytes)
{
    CN_TRY(key_ok(logical_key, false));
    if (bytes.len == 0 || bytes.len > FMT_INLINE_VALUE_MAX) return CN_ERR_ARGUMENT;
    struct one one = {.key = logical_key, .val = bytes.ptr, .len = (uint32_t)bytes.len};
    return one_run(txn, wst, wait, &one, nullptr);
}

cn_status store_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, cn_slice logical_key)
{
    CN_TRY(key_ok(logical_key, false));
    struct one one = {.key = logical_key, .kind = 1};
    return one_run(txn, wst, wait, &one, nullptr);
}

cn_status store_add(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, cn_slice logical_key,
                    int64_t delta)
{
    CN_TRY(key_ok(logical_key, true));
    struct one one = {.key = logical_key, .kind = 2, .add = delta};
    return one_run(txn, wst, wait, &one, nullptr);
}

/* ---- relationships ---- */

struct rel {
    uint64_t graph, src, type, dst;
};

/* v[0] rel_id, v[1] and v[2] the end nodes' label sets as read, v[3] whether the type has endpoint rules. Writes first,
 * then the end checks under each end's guard (07-mvcc.md, the conflict table). */
static cn_status rel_create_step(const struct txn *, const struct wstate *state, const void *arg, uint32_t idx,
                                 struct step *step)
{
    const struct rel *rel = arg;
    const uint64_t rel_id = state->v[0];
    static const uint8_t no_props[8] = {0};
    switch (idx) {
    case 0:
        store_key_ids(&step->key, FMT_KS_OUT, (const uint64_t[]){rel->graph, rel->src, rel->type, rel->dst, rel_id}, 5);
        step_put(step, no_props, 8);
        break;
    case 1:
        store_key_ids(&step->key, FMT_KS_IN, (const uint64_t[]){rel->graph, rel->dst, rel->type, rel->src, rel_id}, 5);
        step_put(step, nullptr, 0);
        break;
    case 2:
        store_key_ids(&step->key, FMT_KS_RTYPE, (const uint64_t[]){rel->graph, rel->type, rel->src, rel_id}, 4);
        step_put(step, nullptr, 0);
        break;
    case 3: stat_key(&step->key, rel->graph, STAT_RELS, rel->type, 0), step_add(step, 1); break;
    case 4: stat_key(&step->key, rel->graph, STAT_RELS, 0, 0), step_add(step, 1); break;
    case 5:
    case 6:
        store_key_ids(&step->key, FMT_KS_NODE, (const uint64_t[]){rel->graph, idx == 5 ? rel->src : rel->dst}, 2);
        step->rec = CHECK_NODE;
        step->labels = state->v[idx - 4];
        step->add = (int64_t)state->v[3];
        break;
    default: CN_ASSERT(false);
    }
    return CN_OK;
}

/* The node's label set at the writer's view; found false when the node is not visible. */
static cn_status node_labels(struct txn *txn, uint64_t graph, uint64_t node, bool *found, uint64_t *labels)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_NODE, (const uint64_t[]){graph, node}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false;
    CN_TRY(store_point_read(txn, FMT_KS_NODE, graph, 0, store_key_slice(&key), val, &len, &lob, found));
    if (!*found) return CN_OK;
    struct fmt_node_row row;
    base_cursor cur = {val, val + len};
    if (lob || !fmt_node_row_decode(&cur, &row) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    *labels = row.label_set;
    return CN_OK;
}

static cn_status endpoint_ruled(struct txn *txn, uint64_t graph, uint64_t type, bool *ruled);
static cn_status stmt_defer(struct txn *txn, uint64_t fk_id, const struct store_key *group);

/* A later property write can complete a newly created or relabelled element. Check the final image. */
static cn_status defer_presence(struct txn *txn, const struct store_owner *owner)
{
    if (*txn_stmt_state(txn) == nullptr) return CN_OK;
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    struct store_cat_cursor cur;
    struct cat_entry entry;
    store_constraints_open(txn, owner->graph, &cur);
    cn_status status;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        if (entry.kind != CAT_CONSTRAINT) continue;
        struct cat_constraint con;
        CN_TRY(store_cat_constraint_decode(&entry, &con));
        if (con.kind != CAT_CONSTRAINT_NOT_NULL && con.kind != CAT_CONSTRAINT_NODE_KEY) continue;
        if (con.element != (rel ? CAT_ELEM_REL : CAT_ELEM_NODE) || (rel && con.label != owner->type)) continue;
        struct store_key key;
        const uint64_t ids[] = {owner->graph, owner->node, owner->type, owner->dst, owner->rel_id};
        store_key_ids(&key, rel ? FMT_KS_OUT : FMT_KS_NODE, ids, rel ? 5 : 2);
        return stmt_defer(txn, 0, &key);
    }
    return status == CN_EOF ? CN_OK : status;
}

cn_status store_rel_create(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                           uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel_id)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        bool src_ok = false, dst_ok = false;
        CN_TRY(node_labels(txn, graph, src, &src_ok, &state->v[1]));
        CN_TRY(node_labels(txn, graph, dst, &dst_ok, &state->v[2]));
        if (!src_ok || !dst_ok) return CN_ERR_ENTITY_NOT_FOUND;
        bool ruled = false;
        CN_TRY(endpoint_ruled(txn, graph, type, &ruled));
        state->v[3] = ruled;
        CN_TRY(graph_start(txn, state, graph));
        CN_TRY(txn_seq_take(txn, FMT_SEQ_REL_ID, graph, 1, wait, &state->v[0]));
        // Its ends' labels are checked at the statement's end, so a later SET in the statement can give them.
        if (ruled) {
            struct store_key key;
            store_key_ids(&key, FMT_KS_OUT, (const uint64_t[]){graph, src, type, dst, state->v[0]}, 5);
            CN_TRY(stmt_defer(txn, 0, &key));
        } else {
            const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP, .graph = graph, .node = src,
                                              .type = type, .dst = dst, .rel_id = state->v[0]};
            CN_TRY(defer_presence(txn, &owner));
        }
        state->started = true;
    }
    const struct rel rel = {graph, src, type, dst};
    CN_TRY(run(txn, state, wait, rel_create_step, &rel, 7));
    *rel_id = state->v[0];
    return CN_OK;
}

/* ---- quads ---- */

struct quad {
    uint64_t graph;
    const uint64_t *spog;
};

static void quad_key(struct store_key *key, uint16_t tag, uint64_t graph, const uint64_t quad[4])
{
    static const uint8_t order[4][4] = {{0, 1, 2, 3}, {1, 2, 0, 3}, {2, 0, 1, 3}, {3, 0, 1, 2}};
    const uint8_t *ord = order[tag - FMT_KS_SPOG];
    store_key_ids(key, tag, (const uint64_t[]){graph, quad[ord[0]], quad[ord[1]], quad[ord[2]], quad[ord[3]]}, 5);
}

static uint32_t quad_orders(const struct wstate *state)
{
    return (state->options & STORE_GRAPH_INDEX) != 0 ? 4 : 3;
}

/* v[0] the named graph's new KS_GRAPHS flags, or UINT64_MAX when its row stays; v[1] its generation. Steps: the
 * orders, the counts, then for an insert into a named graph its row when that changes and its check. */
static cn_status quad_step(const struct txn *, const struct wstate *state, const void *arg, uint32_t idx,
                           struct step *step)
{
    const struct quad *quad = arg;
    const bool put = !state->flag;
    const uint64_t named_graph = quad->spog[3];
    const uint32_t orders = quad_orders(state);
    if (idx < orders) {
        quad_key(&step->key, (uint16_t)(FMT_KS_SPOG + idx), quad->graph, quad->spog);
        if (put)
            step_put(step, nullptr, 0);
        else
            step_del(step);
        return CN_OK;
    }
    idx -= orders;
    if (idx < 3) {
        stat_key(&step->key, quad->graph, STAT_QUADS, idx == 0 ? quad->spog[1] : 0, idx == 2 ? named_graph : 0);
        step_add(step, put ? 1 : -1);
        return CN_OK;
    }
    store_key_ids(&step->key, FMT_KS_GRAPHS, (const uint64_t[]){quad->graph, named_graph}, 2);
    if (idx == 4 || state->v[0] == UINT64_MAX) {
        step_check(step);
        return CN_OK;
    }
    uint8_t row[FMT_GRAPHS_ROW_BYTES];
    base_wcursor out = {row, row + sizeof row};
    const struct fmt_graphs_row grow = {
        .generation = state->v[1], .flags = (uint8_t)state->v[0], .catalog_id = state->catalog};
    CN_ASSERT(fmt_graphs_row_encode(&grow, &out));
    step_put(step, row, sizeof row);
    return CN_OK;
}

static cn_status quad_exists(struct txn *txn, uint64_t graph, const uint64_t spog[4], bool *found)
{
    struct store_key key;
    quad_key(&key, FMT_KS_SPOG, graph, spog);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false;
    return store_point_read(txn, FMT_KS_SPOG, graph, 0, store_key_slice(&key), val, &len, &lob, found);
}

/* The named graph's visible row; found false when it was never listed. */
static cn_status graphs_row(struct txn *txn, uint64_t graph, uint64_t named_graph, struct fmt_graphs_row *row,
                            bool *found)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_GRAPHS, (const uint64_t[]){graph, named_graph}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false;
    CN_TRY(store_point_read(txn, FMT_KS_GRAPHS, graph, 0, store_key_slice(&key), val, &len, &lob, found));
    if (!*found) return CN_OK;
    base_cursor cur = {val, val + len};
    if (lob || !fmt_graphs_row_decode(&cur, row) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

static uint32_t quad_steps(const struct wstate *state, const uint64_t spog[4])
{
    const uint32_t n = quad_orders(state) + 2;
    if (spog[3] == 0) return n;
    if (state->flag) return n + 1;
    return state->v[0] == UINT64_MAX ? n + 2 : n + 3;
}

cn_status store_quad_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                         const uint64_t spog[4], bool *was_new)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        bool found = false;
        CN_TRY(graph_start(txn, state, graph));
        CN_TRY(quad_exists(txn, graph, spog, &found));
        state->v[2] = !found;
        state->v[0] = UINT64_MAX;
        if (!found && spog[3] != 0) {
            struct fmt_graphs_row row = {0};
            bool listed = false;
            CN_TRY(graphs_row(txn, graph, spog[3], &row, &listed));
            // The first quad of an unlisted or dropped graph lists it, as CREATE GRAPH would, without EXPLICIT.
            if (!listed || (row.flags & FMT_GRAPHS_DROPPED) != 0) {
                state->v[0] = 0;
                state->v[1] = listed ? row.generation + 1 : 1;
            }
        }
        state->started = true;
    }
    *was_new = state->v[2] != 0;
    if (!*was_new) return CN_OK;
    const struct quad quad = {graph, spog};
    return run(txn, state, wait, quad_step, &quad, quad_steps(state, spog));
}

cn_status store_quad_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                         const uint64_t spog[4], bool *existed)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        bool found = false;
        CN_TRY(graph_start(txn, state, graph));
        CN_TRY(quad_exists(txn, graph, spog, &found));
        state->v[2] = found;
        state->v[0] = UINT64_MAX;
        state->flag = true;
        state->started = true;
    }
    *existed = state->v[2] != 0;
    if (!*existed) return CN_OK;
    const struct quad quad = {graph, spog};
    return run(txn, state, wait, quad_step, &quad, quad_steps(state, spog));
}

/* ---- nodes ---- */

struct node_change {
    uint64_t graph, node;
    struct fmt_node_row row;           /* the record to write; label_set UINT64_MAX for a delete */
    const struct store_set *old, *now; /* the label sets before and after */
    const struct store_set *props;     /* a delete: the property set */
    bool exists_change;                /* create or delete: the all-nodes count moves */
};

/* The record, then per label of the old set its entry and count when the new set lacks it, per label of the new set
 * the same when the old set lacks it, the all-nodes count on create or delete, a delete's property tombstones and
 * counts, then a delete's adjacency checks. */
static cn_status node_step(const struct txn *txn, const struct wstate *, const void *arg, uint32_t idx,
                           struct step *step)
{
    const struct node_change *chg = arg;
    const bool del = chg->row.label_set == UINT64_MAX;
    if (idx == 0) {
        store_key_ids(&step->key, FMT_KS_NODE, (const uint64_t[]){chg->graph, chg->node}, 2);
        if (del) {
            step_del(step);
            return CN_OK;
        }
        uint8_t row[16];
        base_wcursor out = {row, row + sizeof row};
        CN_ASSERT(fmt_node_row_encode(&chg->row, &out));
        step_put(step, row, sizeof row);
        return CN_OK;
    }
    idx--;
    if (idx < 2 * (chg->old->n + chg->now->n)) {
        const bool add = idx >= 2 * chg->old->n;
        const uint64_t pos = add ? idx - 2 * chg->old->n : idx;
        uint64_t label = 0, where = 0;
        bool kept = false;
        CN_TRY(store_set_at(txn, add ? chg->now : chg->old, pos / 2, &label));
        CN_TRY(store_set_find(txn, add ? chg->old : chg->now, label, &where, &kept));
        if (kept) {
            step_skip(step);
        } else if (pos % 2 == 0) {
            store_key_ids(&step->key, FMT_KS_LABEL, (const uint64_t[]){chg->graph, label, chg->node}, 3);
            if (add)
                step_put(step, nullptr, 0);
            else
                step_del(step);
        } else {
            stat_key(&step->key, chg->graph, STAT_NODES, label, 0);
            step_add(step, add ? 1 : -1);
        }
        return CN_OK;
    }
    idx -= (uint32_t)(2 * (chg->old->n + chg->now->n));
    if (chg->exists_change && idx == 0) {
        stat_key(&step->key, chg->graph, STAT_NODES, 0, 0);
        step_add(step, del ? -1 : 1);
        return CN_OK;
    }
    idx -= chg->exists_change ? 1 : 0;
    if (idx < 2 * chg->props->n) {
        uint64_t prop = 0;
        CN_TRY(store_set_at(txn, chg->props, idx / 2, &prop));
        if (idx % 2 == 0) {
            store_key_ids(&step->key, FMT_KS_NPROP, (const uint64_t[]){chg->graph, prop, chg->node}, 3);
            step_del(step);
        } else {
            stat_key(&step->key, chg->graph, STAT_PROP_VALUES, prop, 1);
            step_add(step, -1);
        }
        return CN_OK;
    }
    idx -= (uint32_t)(2 * chg->props->n);
    store_key_ids(&step->key, idx == 0 ? FMT_KS_OUT : FMT_KS_IN, (const uint64_t[]){chg->graph, chg->node}, 2);
    step_check(step);
    return CN_OK;
}

/* The step count of a change; CN_ERR_ARGUMENT past what a step index counts. */
static cn_status node_steps(const struct node_change *chg, uint32_t *n)
{
    const bool del = chg->row.label_set == UINT64_MAX;
    const uint64_t total =
        1 + 2 * (chg->old->n + chg->now->n) + (chg->exists_change ? 1u : 0u) + 2 * chg->props->n + (del ? 2u : 0u);
    if (total >= UINT32_MAX) return CN_ERR_ARGUMENT;
    *n = (uint32_t)total;
    return CN_OK;
}

/* Label and property sets of one change, too large for a frame: at the end of the decode scratch slab, past what the
 * point reads and the step scratch use. */
/* KEYS_SLOT + 1 and + 2 keep one step's progress, for keys_change's definitions and then for the user id and the
 * meta-properties, each after the one before has ended. */
enum : uint32_t { NOTIFY_SLOT = 11, KEYS_SLOT = 20, STEP_SLOT = KEYS_SLOT + 1 };

static bool has(const uint64_t *ids, uint32_t n, uint64_t id)
{
    for (uint32_t i = 0; i < n; i++)
        if (ids[i] == id) return true;
    return false;
}

static cn_status set_has(const struct txn *txn, const struct store_set *set, uint64_t id, bool *found)
{
    uint64_t pos = 0;
    return store_set_find(txn, set, id, &pos, found);
}

struct node_work {
    struct store_set a, b, empty;
};

static struct node_work *node_work(const struct txn *txn)
{
    return (struct node_work *)((uint8_t *)scratch_of(txn) + MEM_SLAB_BYTES - STORE_WORK_BYTES / 2);
}
static_assert(sizeof(struct node_work) <= STORE_WORK_BYTES / 2);
static_assert(sizeof(struct scratch) <= MEM_SLAB_BYTES - STORE_WORK_BYTES);

static cn_status detach_batch(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait, uint64_t graph,
                              uint64_t node, bool *found);

/* v[0] the node id. */
cn_status store_node_create(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                            uint64_t label_set, uint64_t *node)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        CN_TRY(graph_start(txn, state, graph));
        CN_TRY(txn_seq_take(txn, FMT_SEQ_NODE, graph, 1, wait, &state->v[0]));
        if (label_set != 0)
            CN_TRY(defer_presence(txn, &(struct store_owner){.kind = FMT_TAG_NODE, .graph = graph, .node = state->v[0]}));
        state->started = true;
    }
    struct node_work *work = node_work(txn);
    work->empty = (struct store_set){0};
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, label_set, &work->b));
    const struct node_change chg = {graph, state->v[0], {label_set, 0}, &work->empty, &work->b, &work->empty, true};
    uint32_t n = 0;
    CN_TRY(node_steps(&chg, &n));
    CN_TRY(run(txn, state, wait, node_step, &chg, n));
    *node = state->v[0];
    return CN_OK;
}

/* v[0] the old label set, v[1] the property set, as read before the first install. */
/* The owner's value of prop: decoded inline, or its LOB_REF; *found false when it has none. buf holds the inline
 * bytes. */
static cn_status owner_value(struct txn *txn, const struct store_owner *owner, uint64_t prop,
                             uint8_t buf[STORE_DVAL_MAX], val_ref *out, bool *found)
{
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    const uint16_t tag = rel ? FMT_KS_EPROP : FMT_KS_NPROP;
    struct store_key key;
    store_key_ids(&key, tag, (const uint64_t[]){owner->graph, prop, rel ? owner->rel_id : owner->node}, 3);
    uint32_t len = 0;
    bool lob = false;
    CN_TRY(store_point_read(txn, tag, owner->graph, 0, store_key_slice(&key), buf, &len, &lob, found));
    if (!*found) return CN_OK;
    base_cursor cur = {buf, buf + len};
    if (!lob) return val_decode(&cur, out) && cur.p == cur.end ? CN_OK : CN_ERR_CORRUPT_PAGE;
    const struct txn_env *env = txn_env(txn);
    lob_loc loc = {0};
    if (!fmt_lob_decode(&cur, &loc.lob) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    loc = lob_loc_of(env->pool, env->sm, &loc.lob);
    *out = (val_ref){.tag = FMT_TAG_LOB_REF};
    static_assert(sizeof loc <= sizeof out->u.raw);
    memcpy(out->u.raw, &loc, sizeof loc);
    return CN_OK;
}

/* Tells each registered index whose coverage of owner moves: (null, value) on entry, (value, null) on exit, per
 * indexed property the owner has. A node's coverage follows its label sets before and after (after UINT64_MAX for a
 * delete); a relationship is only deleted. v[slot] is the place, index * CAT_PROPS_MAX +
 * property, and v[slot + 1] whether its prep was set up. */
static cn_status coverage_notify(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait,
                                 const struct store_owner *owner, uint64_t before, uint64_t after, uint32_t slot)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (stmt == nullptr) return CN_OK;
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    struct node_work *work = node_work(txn);
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, rel ? 0 : before, &work->a));
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, rel || after == UINT64_MAX ? 0 : after, &work->b));
    for (; state->v[slot] < (uint64_t)stmt->n * CAT_PROPS_MAX; state->v[slot]++) {
        struct store_stmt_index *ent = &stmt->entries[state->v[slot] / CAT_PROPS_MAX];
        const struct cat_index *def = ent->index;
        const uint32_t pos = (uint32_t)(state->v[slot] % CAT_PROPS_MAX);
        if (def->graph != owner->graph || def->element != (rel ? CAT_ELEM_REL : CAT_ELEM_NODE) || pos >= def->n_props)
            continue;
        bool covered_before = rel && def->label == owner->type, covered_after = false;
        if (!rel) {
            CN_TRY(set_has(txn, &work->a, def->label, &covered_before));
            CN_TRY(set_has(txn, &work->b, def->label, &covered_after));
        }
        if (covered_before == covered_after) continue;
        uint8_t buf[STORE_DVAL_MAX];
        val_ref value;
        bool found = false;
        CN_TRY(owner_value(txn, owner, def->props[pos], buf, &value, &found));
        if (!found) continue;
        const struct store_index_ops *ops = store_index_ops(ent->kind);
        // An exit or a delete starts from a clean prep too: on_change skips prep->done installs.
        if (state->v[slot + 1] == 0) {
            memset(&ent->prep, 0, sizeof ent->prep);
            if (covered_after) CN_TRY(ops->prepare(txn, def, &value, &ent->state, wait, &ent->prep));
            state->v[slot + 1] = 1;
        }
        CN_TRY(ops->on_change(txn, def, owner, def->props[pos], covered_before ? &value : nullptr,
                              covered_after ? &value : nullptr, &ent->state, stmt->ctx, &ent->change, wait,
                              &ent->prep));
        memset(&ent->change, 0, sizeof ent->change);
        state->v[slot + 1] = 0;
    }
    return CN_OK;
}

/* ---- KS_KEY and KS_FKEY entries ---- */

static cn_status constraint_fail(struct txn *txn, struct base_error *err, uint64_t id);

/* A declaration that keeps entries: a value index or a uniqueness or key constraint (KS_KEY, the last two checked),
 * or a foreign key (KS_FKEY, child nodes only), whose parent is the keyed constraint parent_id. */
struct key_def {
    uint64_t id, label, index, parent_id;
    uint64_t props[CAT_PROPS_MAX];
    uint16_t tag;
    uint8_t element, n_props;
    bool unique;
};

static cn_status key_def_of(const struct cat_entry *entry, struct key_def *out, bool *keyed)
{
    *keyed = false;
    if (entry->kind == CAT_INDEX) {
        struct cat_index idx;
        CN_TRY(store_cat_index_decode(entry, &idx));
        if (idx.index_kind != CAT_INDEX_VALUE || idx.key_index == 0) return CN_OK;
        *out = (struct key_def){.id = idx.id,
                                .label = idx.label,
                                .index = idx.key_index,
                                .tag = FMT_KS_KEY,
                                .element = idx.element,
                                .n_props = idx.n_props};
        memcpy(out->props, idx.props, sizeof out->props);
        *keyed = true;
        return CN_OK;
    }
    if (entry->kind != CAT_CONSTRAINT) return CN_OK;
    struct cat_constraint con;
    CN_TRY(store_cat_constraint_decode(entry, &con));
    const bool is_fk = con.kind == CAT_CONSTRAINT_FOREIGN_KEY;
    if ((con.kind != CAT_CONSTRAINT_UNIQUE && con.kind != CAT_CONSTRAINT_NODE_KEY && !is_fk) || con.key_index == 0)
        return CN_OK;
    if (is_fk && (con.spec.len != 8 || con.element != CAT_ELEM_NODE)) return CN_ERR_CORRUPT_PAGE;
    *out = (struct key_def){.id = con.id,
                            .label = con.label,
                            .index = con.key_index,
                            .tag = is_fk ? FMT_KS_FKEY : FMT_KS_KEY,
                            .element = con.element,
                            .n_props = con.n_props,
                            .unique = !is_fk};
    for (uint32_t i = 0; is_fk && i < 8; i++) out->parent_id |= (uint64_t)con.spec.ptr[i] << (8 * i);
    memcpy(out->props, con.props, sizeof out->props);
    *keyed = true;
    return CN_OK;
}

/* A foreign key's parent: the keyed constraint whose KS_KEY entries its rows reference. */
static cn_status parent_def(struct txn *txn, const struct key_def *def, struct key_def *out)
{
    struct cat_entry entry;
    bool keyed = false;
    CN_TRY(store_catalog_get(txn, CAT_CONSTRAINT, def->parent_id, &entry));
    CN_TRY(key_def_of(&entry, out, &keyed));
    return keyed && out->unique && out->n_props == def->n_props ? CN_OK : CN_ERR_CORRUPT_PAGE;
}

/* What moves an owner's entries: one property's value (prop_change), or its label set from before to after, after
 * UINT64_MAX for a delete. A relationship's coverage follows its type alone. */
struct key_change {
    const struct store_owner *owner;
    uint64_t before, after, prop;
    const val_ref *old_v, *new_v;
    bool prop_change;
};

/* Where a tuple comes from: def's properties of owner, with prop's value given instead of read when give is set. */
struct tuple_src {
    const struct key_def *def;
    const struct store_owner *owner;
    const val_ref *given;
    uint64_t prop;
    bool give;
};

static struct tuple_src change_tuple(const struct key_def *def, const struct key_change *chg, bool after)
{
    return (struct tuple_src){def, chg->owner, after ? chg->new_v : chg->old_v, chg->prop, chg->prop_change};
}

struct tuple_read {
    struct txn *txn;
    struct tuple_src src;
    uint8_t buf[STORE_DVAL_MAX];
};

static cn_status tuple_value(void *ctx, uint32_t idx, val_ref *out, bool *present)
{
    struct tuple_read *read = ctx;
    const struct tuple_src *src = &read->src;
    if (src->give && src->def->props[idx] == src->prop) {
        *present = src->given != nullptr;
        if (*present) *out = *src->given;
        return CN_OK;
    }
    return owner_value(read->txn, src->owner, src->def->props[idx], read->buf, out, present);
}

static uint64_t be64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value = value << 8 | bytes[i];
    return value;
}

/* The owner an entry's last bytes name, of kind and graph like's. */
static bool owner_of(cn_slice bytes, const struct store_owner *like, struct store_owner *out)
{
    *out = (struct store_owner){.kind = like->kind, .graph = like->graph};
    if (bytes.len != (like->kind == FMT_TAG_RELATIONSHIP ? 32u : 8u)) return false;
    out->node = be64(bytes.ptr);
    if (like->kind != FMT_TAG_RELATIONSHIP) return true;
    out->type = be64(bytes.ptr + 8);
    out->dst = be64(bytes.ptr + 16);
    out->rel_id = be64(bytes.ptr + 24);
    return true;
}

/* One definition's entry change, in the work area while its steps run. A foreign key's check key is the parent's
 * KS_KEY prefix of the new tuple. */
struct key_scan {
    struct store_key low, found;
    uint32_t val_len;
    uint8_t val[STORE_DVAL_MAX];
};
struct key_work {
    struct store_key old_key, new_key, check_key, probe;
    struct key_scan scan[2];
    uint64_t graph, index;
    uint16_t old_prefix, prefix;
    bool has_old, has_new, old_cut, new_cut, kept;
    uint8_t check; /* 0, CHECK_UNIQUE or CHECK_PARENT */
    uint8_t elem_len;
    uint8_t elem[1 + 5 * 8]; /* KS_USERID's value */
};

static struct key_work *key_work(const struct txn *txn)
{
    return (struct key_work *)((uint8_t *)scratch_of(txn) + MEM_SLAB_BYTES - STORE_WORK_BYTES);
}
static_assert(sizeof(struct key_work) <= STORE_WORK_BYTES / 2);

static cn_status entry_key(struct txn *txn, const struct key_def *def, const struct key_change *chg, bool after,
                           struct store_key *key, bool *present, bool *cut, uint16_t *prefix)
{
    struct tuple_read read = {.txn = txn, .src = change_tuple(def, chg, after)};
    CN_TRY(store_key_tuple(txn, def->tag, chg->owner->graph, def->index, def->n_props, tuple_value, &read, key, present,
                           cut));
    if (!*present) return CN_OK;
    *prefix = key->len;
    const struct store_owner *owner = chg->owner;
    store_key_u64(key, owner->node);
    if (owner->kind != FMT_TAG_RELATIONSHIP) return CN_OK;
    store_key_u64(key, owner->type);
    store_key_u64(key, owner->dst);
    store_key_u64(key, owner->rel_id);
    return CN_OK;
}

cn_status store_key_entry(struct txn *txn, uint64_t key_index, const uint64_t *props, uint32_t n_props,
                          const struct store_owner *owner, uint8_t *key, uint32_t *len, bool *present, bool *cut)
{
    struct key_def def = {.index = key_index, .tag = FMT_KS_KEY, .n_props = (uint8_t)n_props};
    *len = 0;
    if (n_props == 0 || n_props > CAT_PROPS_MAX) return CN_ERR_ARGUMENT;
    memcpy(def.props, props, n_props * sizeof *props);
    const struct key_change chg = {.owner = owner};
    struct store_key entry;
    uint16_t prefix = 0;
    CN_TRY(entry_key(txn, &def, &chg, true, &entry, present, cut, &prefix));
    if (!*present) return CN_OK;
    memcpy(key, entry.b, entry.len);
    *len = entry.len;
    return CN_OK;
}

/* index's prefix of the value component key carries: tag, graph and index, then the component. */
static void component_key(struct store_key *out, uint16_t tag, uint64_t graph, uint64_t index,
                          const struct store_key *key, uint16_t prefix)
{
    enum : uint16_t { HEAD = 2 + 8 + 8 };
    store_key_ids(out, tag, (const uint64_t[]){graph, index}, 2);
    store_key_bytes(out, (cn_slice){key->b + HEAD, (size_t)(prefix - HEAD)});
}

static bool same_key(const struct store_key *left, const struct store_key *right)
{
    return left->len == right->len && memcmp(left->b, right->b, left->len) == 0;
}

/* The old entry and its cut-key count go, then the new one and its count come, then the check of its group. */
static cn_status key_step(const struct txn *, const struct wstate *, const void *arg, uint32_t idx, struct step *step)
{
    const struct key_work *work = arg;
    const bool present = idx < 2 ? work->has_old : work->has_new;
    const bool cut = idx < 2 ? work->old_cut : work->new_cut;
    if (!present || ((idx == 1 || idx == 3) && (!cut || work->kept)) || (idx == 4 && work->check == 0)) {
        step_skip(step);
        return CN_OK;
    }
    switch (idx) {
    case 0:
        step->key = work->old_key;
        step_del(step);
        break;
    case 2:
        step->key = work->new_key;
        step_put(step, nullptr, 0);
        break;
    case 4:
        step->key = work->check == CHECK_UNIQUE ? work->new_key : work->check_key;
        step->rec = work->check;
        step->add = work->check == CHECK_UNIQUE ? work->prefix : work->check_key.len;
        break;
    default: stat_key(&step->key, work->graph, STAT_INDEX_KEYS, work->index, 0); step_add(step, idx == 1 ? -1 : 1);
    }
    return CN_OK;
}

static bool blocks(const struct txn *txn, const struct txn_status *tstat)
{
    return tstat->state == TXN_ACTIVE || tstat->state == TXN_COMMITTING ||
           (tstat->state == TXN_COMMITTED && tstat->csn > txn_snapshot(txn));
}

/* The other writers' versions of the group under the step key's first add bytes, active or committed after S: with
 * CHECK_UNIQUE a live one of another owner conflicts (07-mvcc.md, unique key and parent delete), with CHECK_PARENT a
 * tombstone (foreign-key insert). The visible ones are left to the reads after the steps. A cut key's group is its
 * 400 bytes and hash, so a candidate there conflicts without a look at its value. */
static cn_status group_check(struct txn *txn, struct scratch *scr)
{
    const struct txn_env *env = txn_env(txn);
    const cn_slice key = store_key_slice(&scr->step.key);
    const cn_slice prefix = {key.ptr, (size_t)scr->step.add};
    const cn_slice mine = {key.ptr + prefix.len, key.len - prefix.len};
    const bool parent = scr->step.rec == CHECK_PARENT;
    const uint64_t own = txn_id(txn);
    cn_status status = bt_group_first(&scr->cur, env->pool, env->sm, txn_view(txn)->delta, prefix);
    for (; status == CN_OK; status = bt_group_next(&scr->cur, prefix)) {
        cn_slice entry, val, logical;
        bool lob = false;
        uint64_t writer = 0;
        uint32_t stmt = 0;
        status = bt_entry(&scr->cur, &entry, &val, &lob);
        if (status != CN_OK) break;
        if (!store_suffix_split(entry, &logical, &writer, &stmt) || val.len == 0 || lob || logical.len < prefix.len)
            return CN_ERR_CORRUPT_PAGE;
        if (writer == own || (val.ptr[0] == FMT_DELTA_TOMBSTONE) != parent) continue;
        if (logical.len - prefix.len == mine.len && memcmp(logical.ptr + prefix.len, mine.ptr, mine.len) == 0) continue;
        struct txn_status tstat;
        status = txn_status_get(txn, writer, true, &tstat);
        if (status != CN_OK) break;
        if (blocks(txn, &tstat)) {
            txn_conflict_note(txn, (uint16_t)(key.ptr[0] << 8 | key.ptr[1]), writer);
            return CN_ERR_CONFLICT;
        }
    }
    return status == CN_EOF ? CN_OK : status;
}

/* Whether the two tuples are equal, value by value in the order of their keys. */
struct tuple_cmp {
    struct val_ctx ctx;
    struct tuple_read a, b;
};

static cn_status tuple_same(struct txn *txn, const struct tuple_src *first, const struct tuple_src *second, bool *same)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    mem_slab slab;
    CN_TRY(mem_slab_get(stmt->runtime, stmt->account, &slab));
    static_assert(sizeof(struct tuple_cmp) <= MEM_SLAB_BYTES);
    struct tuple_cmp *cmp = slab.ptr;
    memset(cmp, 0, sizeof *cmp);
    cmp->ctx.pool = txn_env(txn)->pool;
    cmp->a.txn = cmp->b.txn = txn;
    cmp->a.src = *first;
    cmp->b.src = *second;
    cn_status status = CN_OK;
    *same = true;
    for (uint32_t i = 0; i < first->def->n_props && *same && status == CN_OK; i++) {
        val_ref left, right;
        bool has_left = false, has_right = false;
        int8_t ord = 0;
        uint8_t rel = 0;
        status = tuple_value(&cmp->a, i, &left, &has_left);
        if (status == CN_OK) status = tuple_value(&cmp->b, i, &right, &has_right);
        if (status == CN_OK && has_left && has_right)
            status = val_compare(&left, &right, VAL_CMP_CYPHER, &cmp->ctx, &ord, &rel);
        *same = has_left && has_right && ord == 0;
    }
    mem_slab_put(stmt->runtime, stmt->account, slab);
    return status;
}

cn_status store_key_same(struct txn *txn, const uint64_t *props, uint32_t n_props, const struct store_owner *first,
                         const struct store_owner *second, bool *same)
{
    struct key_def def = {.tag = FMT_KS_KEY, .n_props = (uint8_t)n_props};
    if (n_props == 0 || n_props > CAT_PROPS_MAX) return CN_ERR_ARGUMENT;
    memcpy(def.props, props, n_props * sizeof *props);
    const struct tuple_src a = {.def = &def, .owner = first}, b = {.def = &def, .owner = second};
    return tuple_same(txn, &a, &b, same);
}

/* Each visible entry of the component in prefix, other than skip's owner bytes (none when skip.ptr is null): visit
 * decides whether to go on. Two scans
 * nest: a deferred foreign-key check walks the children with scan 0 and each one's parents with scan 1. */
typedef cn_status visible_fn(struct txn *txn, const void *ctx, cn_slice owner, bool *more);

static cn_status visible_each(struct txn *txn, struct key_scan *scan, uint64_t graph, const struct store_key *prefix,
                              uint64_t index, cn_slice skip, visible_fn *visit, const void *ctx)
{
    uint8_t high[FMT_KEY_MAX];
    uint32_t high_len = prefix->len;
    memcpy(high, prefix->b, high_len);
    while (high_len > 0 && high[high_len - 1] == 0xFF) high_len--;
    CN_ASSERT(high_len > 0);
    high[high_len - 1]++;
    scan->low = *prefix;
    const uint16_t tag = (uint16_t)(prefix->b[0] << 8 | prefix->b[1]);
    for (bool more = true; more;) {
        bool found = false, lob = false;
        uint32_t len = 0;
        CN_TRY(store_first_row(txn, tag, graph, index, store_key_slice(&scan->low), (cn_slice){high, high_len},
                               &scan->found, scan->val, &len, &lob, &found));
        if (!found) return CN_OK;
        scan->val_len = len;
        if (scan->found.len < prefix->len || scan->found.len >= sizeof scan->low.b) return CN_ERR_CORRUPT_PAGE;
        const cn_slice owner = {scan->found.b + prefix->len, (size_t)(scan->found.len - prefix->len)};
        const bool skipped = skip.ptr != nullptr && owner.len == skip.len && memcmp(owner.ptr, skip.ptr, skip.len) == 0;
        if (!skipped) CN_TRY(visit(txn, ctx, owner, &more));
        memcpy(scan->low.b, scan->found.b, scan->found.len);
        scan->low.b[scan->found.len] = 0;
        scan->low.len = (uint16_t)(scan->found.len + 1);
    }
    return CN_OK;
}

/* A visible holder of the value: another owner of a unique key, a parent of a new child row, a child of a parent
 * value going away. Under a cut key, only an equal full tuple counts. */
struct holder {
    const struct key_def *other;
    struct tuple_src mine;
    struct store_owner like;
    bool cut, found;
};

static cn_status holder_seen(struct txn *txn, const void *ctx, cn_slice bytes, bool *more)
{
    struct holder *seen = (struct holder *)ctx;
    struct store_owner other;
    if (!owner_of(bytes, &seen->like, &other)) return CN_ERR_CORRUPT_PAGE;
    bool same = true;
    const struct tuple_src theirs = {.def = seen->other, .owner = &other};
    if (seen->cut) CN_TRY(tuple_same(txn, &seen->mine, &theirs, &same));
    seen->found = same;
    *more = !same;
    return CN_OK;
}

static struct store_owner owner_like(uint64_t graph, uint8_t element)
{
    return (struct store_owner){.kind = element == CAT_ELEM_REL ? FMT_TAG_RELATIONSHIP : FMT_TAG_NODE, .graph = graph};
}

/* A foreign-key group the statement touched, kept for its end: the foreign key's id, the key's length, the KS_FKEY
 * prefix of the referenced tuple. */
static cn_status stmt_defer(struct txn *txn, uint64_t fk_id, const struct store_key *group)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (!stmt->defer_open) {
        struct run_ctx ctx = *stmt->ctx;
        CN_TRY(tmp_stream_create(&ctx, TMP_REWINDABLE, &stmt->deferred));
        stmt->defer_open = true;
    }
    uint8_t head[10];
    for (uint32_t i = 0; i < 8; i++) head[i] = (uint8_t)(fk_id >> (8 * i));
    head[8] = (uint8_t)group->len;
    head[9] = (uint8_t)(group->len >> 8);
    CN_TRY(tmp_stream_append(&stmt->deferred, (cn_slice){head, sizeof head}));
    return tmp_stream_append(&stmt->deferred, store_key_slice(group));
}

/* A visible child at the statement's end needs a visible parent holding its tuple. */
struct orphan {
    const struct key_def *fk, *parent;
    struct key_work *work;
    uint64_t graph;
    bool found;
};

static cn_status orphan_seen(struct txn *txn, const void *ctx, cn_slice bytes, bool *more)
{
    struct orphan *check = (struct orphan *)ctx;
    struct key_work *work = check->work;
    struct store_owner child;
    if (!owner_of(bytes, &(struct store_owner){.kind = FMT_TAG_NODE, .graph = check->graph}, &child))
        return CN_ERR_CORRUPT_PAGE;
    struct tuple_read read = {.txn = txn, .src = {.def = check->fk, .owner = &child}};
    bool present = false, cut = false;
    CN_TRY(store_key_tuple(txn, FMT_KS_KEY, check->graph, check->parent->index, check->fk->n_props, tuple_value, &read,
                           &work->probe, &present, &cut));
    if (!present) return CN_ERR_CORRUPT_PAGE;
    struct holder seen = {.other = check->parent,
                          .mine = {.def = check->fk, .owner = &child},
                          .like = owner_like(check->graph, check->parent->element),
                          .cut = cut};
    CN_TRY(visible_each(txn, &work->scan[1], check->graph, &work->probe, check->parent->index, (cn_slice){nullptr, 0},
                        holder_seen, &seen));
    check->found = !seen.found;
    *more = seen.found;
    return CN_OK;
}

static cn_status endpoint_end(struct txn *txn, const struct store_key *key, uint64_t *broken);

cn_status store_stmt_check(struct txn *txn)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    if (stmt == nullptr || !stmt->defer_open) return CN_OK;
    stmt->defer_open = false;
    struct tmp_reader reader;
    cn_status status = tmp_stream_seal(&stmt->deferred);
    if (status == CN_OK) status = tmp_reader_open(&stmt->deferred, &reader);
    if (status != CN_OK) {
        tmp_stream_drop(&stmt->deferred);
        return status;
    }
    struct key_work *work = key_work(txn);
    for (bool orphan = false; status == CN_OK && !orphan;) {
        uint8_t head[10];
        uint32_t n = 0;
        status = tmp_stream_read(&reader, head, sizeof head, &n);
        if (status == CN_EOF) {
            status = CN_OK;
            break;
        }
        const uint32_t len = (uint32_t)head[8] | (uint32_t)head[9] << 8;
        if (status == CN_OK && (n != sizeof head || len > sizeof work->check_key.b)) status = CN_ERR_CORRUPT_TEMP;
        if (status == CN_OK) status = tmp_stream_read(&reader, work->check_key.b, len, &n);
        if (status == CN_OK && n != len) status = CN_ERR_CORRUPT_TEMP;
        work->check_key.len = (uint16_t)len;
        uint64_t id = 0;
        id |= base_le64(head);
        if (status == CN_OK && id == 0) {
            uint64_t broken = 0;
            status = endpoint_end(txn, &work->check_key, &broken);
            if (status == CN_OK && broken != 0) status = constraint_fail(txn, stmt->ctx->error, broken);
            orphan = broken != 0;
            continue;
        }
        struct cat_entry entry;
        struct key_def fk_def, parent;
        bool keyed = false;
        if (status == CN_OK) status = store_catalog_get(txn, CAT_CONSTRAINT, id, &entry);
        if (status == CN_OK) status = key_def_of(&entry, &fk_def, &keyed);
        if (status == CN_OK && (!keyed || fk_def.tag != FMT_KS_FKEY)) status = CN_ERR_CORRUPT_PAGE;
        if (status == CN_OK) status = parent_def(txn, &fk_def, &parent);
        const uint64_t graph = be64(work->check_key.b + 2);
        struct orphan check = {&fk_def, &parent, work, graph, false};
        if (status == CN_OK)
            status = visible_each(txn, &work->scan[0], graph, &work->check_key, fk_def.index, (cn_slice){nullptr, 0},
                                  orphan_seen, &check);
        if (status == CN_OK && check.found) status = constraint_fail(txn, stmt->ctx->error, fk_def.id);
        orphan = check.found;
    }
    tmp_reader_close(&reader);
    tmp_stream_drop(&stmt->deferred);
    return status;
}

/* A parent value going away: another writer's child of it conflicts now, and the statement's end checks that no visible
 * child is left without a parent (NO ACTION, 07-mvcc.md). */
static cn_status children_check(struct txn *txn, struct sch_wait_desc *wait, const struct key_def *def,
                                struct key_work *work)
{
    struct store_cat_cursor cur;
    struct cat_entry entry;
    store_constraints_open(txn, work->graph, &cur);
    cn_status status;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        struct key_def fk_def;
        bool keyed = false;
        CN_TRY(key_def_of(&entry, &fk_def, &keyed));
        if (!keyed || fk_def.tag != FMT_KS_FKEY || fk_def.parent_id != def->id) continue;
        component_key(&work->check_key, FMT_KS_FKEY, work->graph, fk_def.index, &work->old_key, work->old_prefix);
        // The check holds no state, so a wait runs it again from the start.
        struct scratch *scr = scratch_of(txn);
        struct store_wstate sub = {0};
        scr->step.key = work->check_key;
        scr->step.rec = CHECK_UNIQUE;
        scr->step.add = work->check_key.len;
        scr->step.lob = false;
        CN_TRY(step_run(txn, (struct wstate *)sub.opaque, wait, scr, 0));
        CN_TRY(stmt_defer(txn, fk_def.id, &work->check_key));
    }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status label_covers(struct txn *txn, uint64_t label_set, uint64_t label, bool *out)
{
    struct store_set *set = &node_work(txn)->a;
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, label_set, set));
    return set_has(txn, set, label, out);
}

/* One definition's part of chg: v[slot + 1] and v[slot + 2] keep its steps' progress. */
static cn_status key_entries(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait,
                             const struct key_change *chg, const struct key_def *def, uint32_t slot)
{
    const struct store_owner *owner = chg->owner;
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    if (def->element != (rel ? CAT_ELEM_REL : CAT_ELEM_NODE)) return CN_OK;
    if (chg->prop_change && !has(def->props, def->n_props, chg->prop)) return CN_OK;
    bool before = rel && def->label == owner->type, after = before && chg->after != UINT64_MAX;
    if (!rel) {
        CN_TRY(label_covers(txn, chg->before, def->label, &before));
        if (chg->after != UINT64_MAX) CN_TRY(label_covers(txn, chg->after, def->label, &after));
    }
    if ((!chg->prop_change && before == after) || (!before && !after)) return CN_OK;
    struct store_stmt *stmt = *txn_stmt_state(txn);
    // The old value of a property change and the error's channel live in the statement's state.
    if (stmt == nullptr) return CN_ERR_MISUSE;
    struct key_work *work = key_work(txn);
    work->has_old = work->has_new = false;
    if (before)
        CN_TRY(entry_key(txn, def, chg, false, &work->old_key, &work->has_old, &work->old_cut, &work->old_prefix));
    if (after) CN_TRY(entry_key(txn, def, chg, true, &work->new_key, &work->has_new, &work->new_cut, &work->prefix));
    // A cut key can keep its bytes while the value changes: the entry is written again for others' checks, and checked.
    work->kept = work->has_old && work->has_new && same_key(&work->old_key, &work->new_key);
    if (work->kept && !work->new_cut) return CN_OK;
    bool old_goes = work->has_old;
    if (work->kept) {
        const struct tuple_src was = change_tuple(def, chg, false), now = change_tuple(def, chg, true);
        bool same = false;
        CN_TRY(tuple_same(txn, &was, &now, &same));
        old_goes = !same;
        work->has_old = false;
    }
    work->graph = owner->graph;
    work->index = def->index;
    work->check = !work->has_new ? 0 : def->unique ? CHECK_UNIQUE : def->tag == FMT_KS_FKEY ? CHECK_PARENT : 0;
    struct key_def parent = {0};
    if (work->check == CHECK_PARENT) {
        CN_TRY(parent_def(txn, def, &parent));
        component_key(&work->check_key, FMT_KS_KEY, work->graph, parent.index, &work->new_key, work->prefix);
    }
    struct store_wstate sub = {0};
    struct wstate *inner = (struct wstate *)sub.opaque;
    inner->done = (uint32_t)state->v[slot + 1];
    inner->appended = (uint32_t)state->v[slot + 2];
    const cn_status status = run(txn, inner, wait, key_step, work, 5);
    state->v[slot + 1] = inner->done;
    state->v[slot + 2] = inner->appended;
    CN_TRY(status);
    if (work->check == CHECK_UNIQUE) {
        // No other owner holds the value in the version the writer sees.
        component_key(&work->check_key, FMT_KS_KEY, work->graph, def->index, &work->new_key, work->prefix);
        struct holder seen = {.other = def,
                              .mine = change_tuple(def, chg, true),
                              .like = owner_like(work->graph, def->element),
                              .cut = work->new_cut};
        const cn_slice mine = {work->new_key.b + work->prefix, (size_t)(work->new_key.len - work->prefix)};
        CN_TRY(visible_each(txn, &work->scan[0], work->graph, &work->check_key, def->index, mine, holder_seen, &seen));
        if (seen.found) return constraint_fail(txn, stmt->ctx->error, def->id);
    } else if (work->check == CHECK_PARENT) {
        component_key(&work->check_key, FMT_KS_FKEY, work->graph, def->index, &work->new_key, work->prefix);
        CN_TRY(stmt_defer(txn, def->id, &work->check_key));
    }
    return def->unique && old_goes ? children_check(txn, wait, def, work) : CN_OK;
}

/* Moves the owner's entries for chg, definition by definition: v[slot] counts the catalog entries done. */
static cn_status keys_change(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait,
                             const struct key_change *chg, uint32_t slot)
{
    for (;; state->v[slot]++, state->v[slot + 1] = state->v[slot + 2] = 0) {
        struct store_cat_cursor cur;
        struct cat_entry entry;
        store_constraints_open(txn, chg->owner->graph, &cur);
        cn_status status = CN_OK;
        for (uint64_t i = 0; i <= state->v[slot] && status == CN_OK; i++)
            status = store_constraints_next(txn, &cur, &entry);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        struct key_def def;
        bool keyed = false;
        CN_TRY(key_def_of(&entry, &def, &keyed));
        if (keyed) CN_TRY(key_entries(txn, state, wait, chg, &def, slot));
    }
}

/* ---- endpoint label rules ---- */

/* Every relationship of type has a source with label[0] and a target with label[1]; 0 leaves that end free. */
struct endpoint_rule {
    uint64_t id, type, label[2];
};

static cn_status endpoint_next(struct txn *txn, struct store_cat_cursor *cur, struct endpoint_rule *out)
{
    struct cat_entry entry;
    cn_status status;
    while ((status = store_constraints_next(txn, cur, &entry)) == CN_OK) {
        if (entry.kind != CAT_CONSTRAINT) continue;
        struct cat_constraint con;
        CN_TRY(store_cat_constraint_decode(&entry, &con));
        if (con.kind != CAT_CONSTRAINT_ENDPOINT) continue;
        if (con.element != CAT_ELEM_REL || con.spec.len != 16) return CN_ERR_CORRUPT_PAGE;
        *out = (struct endpoint_rule){.id = con.id, .type = con.label};
        for (uint32_t i = 0; i < 16; i++) out->label[i / 8] |= (uint64_t)con.spec.ptr[i] << (8 * (i % 8));
        return CN_OK;
    }
    return status;
}

static cn_status any_seen(struct txn *, const void *ctx, cn_slice, bool *more)
{
    *(bool *)ctx = true;
    *more = false;
    return CN_OK;
}

/* Whether type has rules; its writes then need the statement's state, whose end checks them. */
static cn_status endpoint_ruled(struct txn *txn, uint64_t graph, uint64_t type, bool *ruled)
{
    struct store_cat_cursor cur;
    struct endpoint_rule rule;
    cn_status status;
    *ruled = false;
    store_constraints_open(txn, graph, &cur);
    while (!*ruled && (status = endpoint_next(txn, &cur, &rule)) == CN_OK) *ruled = rule.type == type;
    if (*ruled) return *txn_stmt_state(txn) == nullptr ? CN_ERR_MISUSE : CN_OK;
    return status == CN_EOF ? CN_OK : status;
}

/* The statement's end check of an endpoint record (07-mvcc.md, D-FK-END): a relationship of a ruled type it created
 * (its KS_OUT key) or a node it dropped a ruled label from (its KS_NODE key). broken: the rule it breaks, or 0. */
static cn_status endpoint_end(struct txn *txn, const struct store_key *key, uint64_t *broken)
{
    struct key_work *work = key_work(txn);
    const bool rel = key->len == 2 + 5 * 8;
    const uint64_t graph = be64(key->b + 2), node = be64(key->b + 10), type = rel ? be64(key->b + 18) : 0;
    uint64_t labels[2] = {0};
    bool found = false, other = false, lob = false;
    *broken = 0;
    if (rel) {
        uint32_t len = 0;
        CN_TRY(
            store_point_read(txn, FMT_KS_OUT, graph, 0, store_key_slice(key), work->scan[0].val, &len, &lob, &found));
        if (!found) return CN_OK;
        CN_TRY(node_labels(txn, graph, be64(key->b + 26), &other, &labels[1]));
    }
    CN_TRY(node_labels(txn, graph, node, &found, &labels[0]));
    if (!found) return CN_OK;
    struct store_cat_cursor cur;
    struct endpoint_rule rule;
    cn_status status;
    store_constraints_open(txn, graph, &cur);
    struct store_owner owner = owner_like(graph, rel ? CAT_ELEM_REL : CAT_ELEM_NODE);
    owner.node = node;
    if (rel) {
        owner.type = type;
        owner.dst = be64(key->b + 26);
        owner.rel_id = be64(key->b + 34);
    }
    struct cat_entry entry;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        if (entry.kind != CAT_CONSTRAINT) continue;
        struct cat_constraint con;
        CN_TRY(store_cat_constraint_decode(&entry, &con));
        if (con.kind != CAT_CONSTRAINT_NOT_NULL && con.kind != CAT_CONSTRAINT_NODE_KEY) continue;
        if (con.element != (rel ? CAT_ELEM_REL : CAT_ELEM_NODE)) continue;
        bool covered = type == con.label;
        if (!rel) CN_TRY(label_covers(txn, labels[0], con.label, &covered));
        if (!covered) continue;
        for (uint32_t i = 0; i < con.n_props; i++) {
            val_ref value;
            CN_TRY(owner_value(txn, &owner, con.props[i], work->scan[0].val, &value, &found));
            if (!found || value.tag == FMT_TAG_NULL) {
                *broken = con.id;
                return CN_OK;
            }
        }
    }
    if (status != CN_EOF) return status;
    store_constraints_open(txn, graph, &cur);
    while ((status = endpoint_next(txn, &cur, &rule)) == CN_OK)
        for (uint32_t end = 0; end < 2 && (!rel || rule.type == type); end++) {
            bool covered = rule.label[end] == 0;
            if (!covered) CN_TRY(label_covers(txn, labels[rel ? end : 0], rule.label[end], &covered));
            if (!covered && !rel) {
                store_key_ids(&work->probe, end == 0 ? FMT_KS_OUT : FMT_KS_IN,
                              (const uint64_t[]){graph, node, rule.type}, 3);
                bool seen = false;
                CN_TRY(
                    visible_each(txn, &work->scan[0], graph, &work->probe, 0, (cn_slice){nullptr, 0}, any_seen, &seen));
                covered = !seen;
            }
            if (!covered) {
                *broken = rule.id;
                return CN_OK;
            }
        }
    return status == CN_EOF ? CN_OK : status;
}

static cn_status endpoint_step(const struct txn *, const struct wstate *, const void *arg, uint32_t, struct step *step)
{
    step->key = *(const struct store_key *)arg;
    step_check(step);
    return CN_OK;
}

/* A label change that drops a label a rule names: another writer's relationship of the rule's type at that end
 * conflicts now, and the statement's end checks the node's own (07-mvcc.md). A wait runs it again whole; a record
 * written twice is checked twice. */
static cn_status endpoint_drop_check(struct txn *txn, struct sch_wait_desc *wait, uint64_t graph, uint64_t node,
                                     uint64_t before, uint64_t after)
{
    struct key_work *work = key_work(txn);
    struct store_cat_cursor cur;
    struct endpoint_rule rule;
    cn_status status;
    bool dropped = false;
    store_constraints_open(txn, graph, &cur);
    while ((status = endpoint_next(txn, &cur, &rule)) == CN_OK)
        for (uint32_t end = 0; end < 2; end++) {
            bool covered_before = false, covered_after = false;
            if (rule.label[end] == 0) continue;
            CN_TRY(label_covers(txn, before, rule.label[end], &covered_before));
            CN_TRY(label_covers(txn, after, rule.label[end], &covered_after));
            if (!covered_before || covered_after) continue;
            if (*txn_stmt_state(txn) == nullptr) return CN_ERR_MISUSE;
            store_key_ids(&work->check_key, end == 0 ? FMT_KS_OUT : FMT_KS_IN,
                          (const uint64_t[]){graph, node, rule.type}, 3);
            struct store_wstate sub = {0};
            CN_TRY(run(txn, (struct wstate *)sub.opaque, wait, endpoint_step, &work->check_key, 1));
            dropped = true;
        }
    if (status != CN_EOF) return status;
    if (!dropped) return CN_OK;
    store_key_ids(&work->check_key, FMT_KS_NODE, (const uint64_t[]){graph, node}, 2);
    return stmt_defer(txn, 0, &work->check_key);
}

/* ---- user ids (KS_USERID) ---- */

/* The element as KS_USERID's value holds it: a node or relationship value. */
static uint32_t element_value(const struct store_owner *owner, uint8_t out[1 + 5 * 8])
{
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    const uint64_t fields[5] = {owner->graph, owner->node, owner->type, owner->dst, owner->rel_id};
    out[0] = owner->kind;
    uint32_t n = 1;
    for (uint32_t field = 0; field < (rel ? 5u : 2u); field++)
        for (uint32_t i = 0; i < 8; i++) out[n++] = (uint8_t)(fields[field] >> (8 * i));
    return n;
}

static bool element_of(const uint8_t *val, uint32_t len, struct store_owner *out)
{
    uint64_t fields[5] = {0};
    const bool rel = len == 41 && val[0] == FMT_TAG_RELATIONSHIP;
    if (!rel && (len != 17 || val[0] != FMT_TAG_NODE)) return false;
    for (uint32_t field = 0; field < (rel ? 5u : 2u); field++)
        fields[field] |= base_le64(val + 1 + 8 * field);
    *out = (struct store_owner){.kind = val[0], .graph = fields[0], .node = fields[1]};
    if (rel) out->type = fields[2], out->dst = fields[3], out->rel_id = fields[4];
    return true;
}

// cppcheck-suppress constParameterCallback ; the store_tuple_fn signature
static cn_status one_value(void *ctx, uint32_t, val_ref *out, bool *present)
{
    *out = *(const val_ref *)ctx;
    *present = true;
    return CN_OK;
}

/* tag, graph, the element kind, then the id's value component, cut past 400 bytes. */
static cn_status userid_group(const struct txn *txn, uint64_t graph, uint8_t kind, const val_ref *id,
                              struct store_key *key, bool *cut)
{
    bool present = false;
    CN_TRY(store_key_tuple(txn, FMT_KS_USERID, graph, 0, 1, one_value, (void *)id, key, &present, cut));
    // store_key_tuple leaves an index after the graph; KS_USERID has the kind byte there.
    enum : uint16_t { AT = 2 + 8 };
    memmove(key->b + AT + 1, key->b + AT + 8, key->len - AT - 8u);
    key->b[AT] = kind;
    key->len = (uint16_t)(key->len - 7);
    return CN_OK;
}

/* What a walk of one id's group finds: the entry of the element itself, whether another element holds the id, and the
 * lowest disambiguator no entry takes. */
struct userid_walk {
    const val_ref *id;
    const struct store_owner *element; /* null: the first holder is the answer */
    struct key_scan *scan;
    struct store_key *mine;
    struct store_owner holder;
    uint32_t next;
    bool cut, found_mine, other;
};

static cn_status userid_seen(struct txn *txn, const void *ctx, cn_slice bytes, bool *more)
{
    struct userid_walk *walk = (struct userid_walk *)ctx;
    struct store_owner owner;
    if (bytes.len != (walk->cut ? 4u : 0u) || !element_of(walk->scan->val, walk->scan->val_len, &owner))
        return CN_ERR_CORRUPT_PAGE;
    const uint32_t disamb =
        walk->cut
            ? (uint32_t)be64((const uint8_t[8]){0, 0, 0, 0, bytes.ptr[0], bytes.ptr[1], bytes.ptr[2], bytes.ptr[3]})
            : 0;
    if (disamb == walk->next) walk->next++;
    if (walk->element != nullptr && memcmp(&owner, walk->element, sizeof owner) == 0) {
        walk->found_mine = true;
        *walk->mine = walk->scan->found;
        return CN_OK;
    }
    bool same = true;
    if (walk->cut) {
        // A cut key's twins are told apart by the id their element holds.
        static const struct key_def by_id = {.props = {FMT_PROP_USERID}, .n_props = 1};
        const struct tuple_src mine = {.def = &by_id, .given = walk->id, .prop = FMT_PROP_USERID, .give = true};
        const struct tuple_src theirs = {.def = &by_id, .owner = &owner};
        CN_TRY(tuple_same(txn, &mine, &theirs, &same));
    }
    if (same && !walk->other) walk->holder = owner;
    walk->other = walk->other || same;
    *more = walk->element != nullptr || !same;
    return CN_OK;
}

static cn_status userid_walk(struct txn *txn, struct key_work *work, uint64_t graph, struct userid_walk *walk,
                             const struct store_key *group)
{
    walk->scan = &work->scan[0];
    return visible_each(txn, walk->scan, graph, group, 0, (cn_slice){nullptr, 0}, userid_seen, walk);
}

cn_status store_userid_find(struct txn *txn, uint64_t graph, uint8_t kind, const val_ref *id, bool *found,
                            struct store_owner *out)
{
    if (kind != FMT_TAG_NODE && kind != FMT_TAG_RELATIONSHIP) return CN_ERR_ARGUMENT;
    struct key_work *work = key_work(txn);
    struct userid_walk walk = {.id = id, .mine = &work->probe};
    CN_TRY(userid_group(txn, graph, kind, id, &work->check_key, &walk.cut));
    CN_TRY(userid_walk(txn, work, graph, &walk, &work->check_key));
    *found = walk.other;
    if (walk.other) *out = walk.holder;
    return CN_OK;
}

static cn_status userid_step(const struct txn *, const struct wstate *, const void *arg, uint32_t idx,
                             struct step *step)
{
    const struct key_work *work = arg;
    if (!(idx == 0 ? work->has_old : work->has_new) || (idx == 0 && work->kept)) {
        step_skip(step);
        return CN_OK;
    }
    step->key = idx == 0 ? work->old_key : work->new_key;
    if (idx == 0) {
        step_del(step);
    } else if (idx == 1) {
        step_put(step, work->elem, work->elem_len);
    } else {
        step->rec = CHECK_UNIQUE;
        step->add = work->prefix;
    }
    return CN_OK;
}

/* The element's user id moves with a change of @id or its delete (07-mvcc.md, user ids): its old entry goes, the new
 * one comes, and another element holding the new id is refused, or conflicts while its writer is active or committed
 * after S. v[slot] and v[slot + 1] keep the steps' progress. */
static cn_status userid_change(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait,
                               const struct key_change *chg, uint32_t slot)
{
    if (chg->prop_change && chg->prop != FMT_PROP_USERID) return CN_OK;
    const struct store_owner *owner = chg->owner;
    struct key_work *work = key_work(txn);
    // cppcheck-suppress variableScope ; old_id borrows from buf after the if
    uint8_t buf[STORE_DVAL_MAX];
    val_ref old_id;
    const val_ref *was = chg->old_v, *now = chg->new_v;
    if (!chg->prop_change) {
        if (chg->after != UINT64_MAX) return CN_OK;
        bool present = false;
        CN_TRY(owner_value(txn, owner, FMT_PROP_USERID, buf, &old_id, &present));
        was = present ? &old_id : nullptr;
        now = nullptr;
    }
    work->has_old = work->has_new = work->kept = false;
    if (was != nullptr) {
        struct userid_walk walk = {.id = was, .element = owner, .mine = &work->old_key};
        CN_TRY(userid_group(txn, owner->graph, owner->kind, was, &work->check_key, &walk.cut));
        CN_TRY(userid_walk(txn, work, owner->graph, &walk, &work->check_key));
        work->has_old = walk.found_mine;
    }
    if (now != nullptr) {
        struct userid_walk walk = {.id = now, .element = owner, .mine = &work->new_key};
        CN_TRY(userid_group(txn, owner->graph, owner->kind, now, &work->check_key, &walk.cut));
        work->prefix = work->check_key.len;
        CN_TRY(userid_walk(txn, work, owner->graph, &walk, &work->check_key));
        if (walk.other) {
            const struct store_stmt *stmt = *txn_stmt_state(txn);
            if (stmt != nullptr) base_error_set(stmt->ctx->error, CN_ERR_CONSTRAINT, 0, "user id already in use");
            return CN_ERR_CONSTRAINT;
        }
        if (!walk.found_mine) {
            work->new_key = work->check_key;
            if (walk.cut)
                for (uint32_t i = 0; i < 4; i++)
                    work->new_key.b[work->new_key.len++] = (uint8_t)(walk.next >> (24 - 8 * i));
        }
        work->kept = walk.found_mine && work->has_old && same_key(&work->old_key, &work->new_key);
        work->has_new = true;
        work->elem_len = (uint8_t)element_value(owner, work->elem);
    }
    if (!work->has_old && !work->has_new) return CN_OK;
    struct store_wstate sub = {0};
    struct wstate *inner = (struct wstate *)sub.opaque;
    inner->done = (uint32_t)state->v[slot];
    inner->appended = (uint32_t)state->v[slot + 1];
    const cn_status status = run(txn, inner, wait, userid_step, work, 3);
    state->v[slot] = inner->done;
    state->v[slot + 1] = inner->appended;
    CN_TRY(status);
    state->v[slot] = state->v[slot + 1] = 0;
    return CN_OK;
}

/* ---- Gremlin meta-properties of a deleted owner ---- */

static cn_status pmeta_step(const struct txn *, const struct wstate *, const void *arg, uint32_t, struct step *step)
{
    step->key = ((const struct key_work *)arg)->scan[0].found;
    step_del(step);
    return CN_OK;
}

/* Tombstones the owner's KS_PMETA entries one at a time, the first visible one each round: v[slot] and v[slot + 1]
 * keep the step's progress, and an entry stays first until its tombstone is in. */
static cn_status pmeta_drop(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait,
                            const struct store_owner *owner, uint32_t slot)
{
    struct key_work *work = key_work(txn);
    struct store_key low;
    store_key_tag(&low, FMT_KS_PMETA);
    store_key_u64(&low, owner->graph);
    store_key_u8(&low, owner->kind);
    store_key_u64(&low, owner->kind == FMT_TAG_RELATIONSHIP ? owner->rel_id : owner->node);
    struct store_key high = low;
    uint32_t last = high.len;
    while (high.b[last - 1] == 0xFF) last--;
    high.b[last - 1]++;
    high.len = (uint16_t)last;
    for (;;) {
        bool found = false, lob = false;
        uint32_t len = 0;
        CN_TRY(store_first_row(txn, FMT_KS_PMETA, owner->graph, 0, store_key_slice(&low), store_key_slice(&high),
                               &work->scan[0].found, work->scan[0].val, &len, &lob, &found));
        if (!found) return CN_OK;
        struct store_wstate sub = {0};
        struct wstate *inner = (struct wstate *)sub.opaque;
        inner->done = (uint32_t)state->v[slot];
        inner->appended = (uint32_t)state->v[slot + 1];
        const cn_status status = run(txn, inner, wait, pmeta_step, work, 1);
        state->v[slot] = inner->done;
        state->v[slot + 1] = inner->appended;
        CN_TRY(status);
        state->v[slot] = state->v[slot + 1] = 0;
    }
}

/* The KS_PMETA entry, then the owner's record put back unchanged: an owner's delete then conflicts with it on the
 * record key in both orders (07-mvcc.md). */
static cn_status pmeta_write(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                             const struct store_owner *owner, const uint64_t meta_ids[3], const val_ref *value)
{
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    if (!rel && owner->kind != FMT_TAG_NODE) return CN_ERR_ARGUMENT;
    struct key_work *work = key_work(txn);
    struct store_key *key = &work->check_key, *record = &work->probe;
    store_key_tag(key, FMT_KS_PMETA);
    store_key_u64(key, owner->graph);
    store_key_u8(key, owner->kind);
    store_key_u64(key, rel ? owner->rel_id : owner->node);
    for (uint32_t i = 0; i < 3; i++) store_key_u64(key, meta_ids[i]);
    if (rel)
        store_key_ids(record, FMT_KS_OUT,
                      (const uint64_t[]){owner->graph, owner->node, owner->type, owner->dst, owner->rel_id}, 5);
    else
        store_key_ids(record, FMT_KS_NODE, (const uint64_t[]){owner->graph, owner->node}, 2);
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_TRY(store_point_read(txn, rel ? FMT_KS_OUT : FMT_KS_NODE, owner->graph, 0, store_key_slice(record),
                            work->scan[0].val, &len, &lob, &found));
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    if (lob) return CN_ERR_CORRUPT_PAGE;
    static_assert(sizeof work->scan[1].val >= FMT_INLINE_VALUE_MAX);
    struct buf_sink buf = {{buf_write}, work->scan[1].val, 0, FMT_INLINE_VALUE_MAX};
    const bool large = value != nullptr && value->tag == FMT_TAG_LOB_REF;
    if (value != nullptr && !large) CN_TRY(val_encode(value, &buf.sink));
    struct one one = {.key = store_key_slice(key),
                      .val = buf.p,
                      .len = buf.len,
                      .kind = value == nullptr ? 1 : 0,
                      .record = store_key_slice(record),
                      .record_val = {work->scan[0].val, len}};
    return one_run(txn, wst, wait, &one, large ? value : nullptr);
}

cn_status store_pmeta_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                          const struct store_owner *owner, uint64_t prop, uint64_t ordinal, uint64_t meta,
                          const val_ref *value)
{
    if (value == nullptr) return CN_ERR_ARGUMENT;
    return pmeta_write(txn, wst, wait, owner, (const uint64_t[]){prop, ordinal, meta}, value);
}

cn_status store_pmeta_del(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                          const struct store_owner *owner, uint64_t prop, uint64_t ordinal, uint64_t meta)
{
    return pmeta_write(txn, wst, wait, owner, (const uint64_t[]){prop, ordinal, meta}, nullptr);
}

cn_status store_node_set_labels(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                                uint64_t node, uint64_t label_set)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        bool found = false;
        struct fmt_node_row row;
        CN_TRY(store_node_row(txn, graph, node, &found, &row));
        if (!found) return CN_ERR_ENTITY_NOT_FOUND;
        CN_TRY(graph_start(txn, state, graph));
        state->v[0] = row.label_set;
        state->v[1] = row.prop_set;
        state->started = true;
    }
    if (state->v[0] == label_set) return CN_OK;
    struct node_work *work = node_work(txn);
    work->empty = (struct store_set){0};
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, state->v[0], &work->a));
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, label_set, &work->b));
    const struct node_change chg = {graph, node, {label_set, state->v[1]}, &work->a, &work->b, &work->empty, false};
    uint32_t n = 0;
    CN_TRY(node_steps(&chg, &n));
    CN_TRY(run(txn, state, wait, node_step, &chg, n));
    // The indexes learn of a coverage change after the install, as of a property change.
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = graph, .node = node};
    CN_TRY(coverage_notify(txn, state, wait, &owner, state->v[0], label_set, NOTIFY_SLOT));
    const struct key_change chg_keys = {.owner = &owner, .before = state->v[0], .after = label_set};
    CN_TRY(keys_change(txn, state, wait, &chg_keys, KEYS_SLOT));
    CN_TRY(endpoint_drop_check(txn, wait, graph, node, state->v[0], label_set));
    return defer_presence(txn, &owner);
}

static cn_status node_depart(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait, uint64_t graph,
                             uint64_t node, uint64_t labels)
{
    // The values leave with the install, so the indexes learn of the delete before it.
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = graph, .node = node};
    CN_TRY(coverage_notify(txn, state, wait, &owner, labels, UINT64_MAX, NOTIFY_SLOT));
    const struct key_change chg_keys = {.owner = &owner, .before = labels, .after = UINT64_MAX};
    CN_TRY(keys_change(txn, state, wait, &chg_keys, KEYS_SLOT));
    CN_TRY(userid_change(txn, state, wait, &chg_keys, STEP_SLOT));
    CN_TRY(pmeta_drop(txn, state, wait, &owner, STEP_SLOT));
    return CN_OK;
}

/* v[0] the label set, v[1] the property set; flag: a detach is deleting relationship v[2..5], its change state in
 * v[7..10], v[13] and v[14]; v[NOTIFY_SLOT] and the word after it the index notification's place. */
cn_status store_node_delete(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                            uint64_t node, bool detach)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        bool found = false;
        struct fmt_node_row row;
        CN_TRY(store_node_row(txn, graph, node, &found, &row));
        if (!found) return CN_ERR_ENTITY_NOT_FOUND;
        CN_TRY(graph_start(txn, state, graph));
        state->v[0] = row.label_set;
        state->v[1] = row.prop_set;
        state->started = true;
    }
    while (detach && state->done == 0) {
        if (!state->flag) {
            bool found = false;
            CN_TRY(detach_batch(txn, state, wait, graph, node, &found));
            if (!found) break;
            if (state->v[18]) {
                state->v[18] = 0;
                continue;
            }
            state->flag = true;
            state->v[7] = state->v[8] = state->v[9] = state->v[10] = state->v[13] = state->v[14] = 0;
            state->v[15] = state->v[16] = state->v[17] = 0;
        }
        // The relationship's own change state lives in v[7] to v[10] across waits.
        struct store_wstate sub = {0};
        struct wstate *inner = (struct wstate *)sub.opaque;
        inner->done = (uint32_t)state->v[7];
        inner->appended = (uint32_t)state->v[8];
        inner->v[0] = state->v[9];
        inner->started = state->v[10] != 0;
        inner->v[NOTIFY_SLOT] = state->v[13];
        inner->v[NOTIFY_SLOT + 1] = state->v[14];
        memcpy(&inner->v[KEYS_SLOT], &state->v[15], 3 * sizeof state->v[0]);
        inner->catalog = state->catalog;
        inner->options = state->options;
        cn_status status = store_rel_delete(txn, &sub, wait, graph, state->v[2], state->v[3], state->v[4], state->v[5]);
        state->v[7] = inner->done;
        state->v[8] = inner->appended;
        state->v[9] = inner->v[0];
        state->v[10] = inner->started;
        state->v[13] = inner->v[NOTIFY_SLOT];
        state->v[14] = inner->v[NOTIFY_SLOT + 1];
        memcpy(&state->v[15], &inner->v[KEYS_SLOT], 3 * sizeof state->v[0]);
        CN_TRY(status);
        state->flag = false;
    }
    if (!state->done) CN_TRY(node_depart(txn, state, wait, graph, node, state->v[0]));
    struct node_work *work = node_work(txn);
    work->empty = (struct store_set){0};
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, state->v[0], &work->a));
    CN_TRY(store_set_open(txn, FMT_NAME_PROP_SET, state->v[1], &work->b));
    const struct node_change chg = {graph, node, {UINT64_MAX, 0}, &work->a, &work->empty, &work->b, true};
    uint32_t n = 0;
    CN_TRY(node_steps(&chg, &n));
    return run(txn, state, wait, node_step, &chg, n);
}

/* ---- relationship delete ---- */

struct rel_del {
    uint64_t graph, src, type, dst, rel_id;
    const struct store_set *props;
};

static cn_status rel_delete_step(const struct txn *txn, const struct wstate *, const void *arg, uint32_t idx,
                                 struct step *step)
{
    const struct rel_del *rel = arg;
    switch (idx) {
    case 0:
        store_key_ids(&step->key, FMT_KS_OUT,
                      (const uint64_t[]){rel->graph, rel->src, rel->type, rel->dst, rel->rel_id}, 5);
        break;
    case 1:
        store_key_ids(&step->key, FMT_KS_IN, (const uint64_t[]){rel->graph, rel->dst, rel->type, rel->src, rel->rel_id},
                      5);
        break;
    case 2:
        store_key_ids(&step->key, FMT_KS_RTYPE, (const uint64_t[]){rel->graph, rel->type, rel->src, rel->rel_id}, 4);
        break;
    case 3:
    case 4:
        stat_key(&step->key, rel->graph, STAT_RELS, idx == 3 ? rel->type : 0, 0);
        step_add(step, -1);
        return CN_OK;
    default: {
        const uint32_t pos = idx - 5;
        uint64_t prop = 0;
        CN_TRY(store_set_at(txn, rel->props, pos / 2, &prop));
        if (pos % 2 == 1) {
            stat_key(&step->key, rel->graph, STAT_PROP_VALUES, prop, 2);
            step_add(step, -1);
            return CN_OK;
        }
        store_key_ids(&step->key, FMT_KS_EPROP, (const uint64_t[]){rel->graph, prop, rel->rel_id}, 3);
    }
    }
    step_del(step);
    return CN_OK;
}

/* v[0] the property set as read before the first install; v[NOTIFY_SLOT] and the word after it the index
 * notification's place. */
cn_status store_rel_delete(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                           uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    const struct store_owner owner = {
        .kind = FMT_TAG_RELATIONSHIP, .graph = graph, .node = src, .type = type, .dst = dst, .rel_id = rel_id};
    if (!state->started) {
        bool found = false;
        CN_TRY(store_rel_props(txn, &owner, &found, &state->v[0]));
        if (!found) return CN_ERR_ENTITY_NOT_FOUND;
        CN_TRY(graph_start(txn, state, graph));
        state->started = true;
    }
    if (state->done == 0) {
        CN_TRY(coverage_notify(txn, state, wait, &owner, 0, UINT64_MAX, NOTIFY_SLOT));
        const struct key_change chg_keys = {.owner = &owner, .after = UINT64_MAX};
        CN_TRY(keys_change(txn, state, wait, &chg_keys, KEYS_SLOT));
        CN_TRY(userid_change(txn, state, wait, &chg_keys, STEP_SLOT));
        CN_TRY(pmeta_drop(txn, state, wait, &owner, STEP_SLOT));
    }
    struct node_work *work = node_work(txn);
    CN_TRY(store_set_open(txn, FMT_NAME_PROP_SET, state->v[0], &work->b));
    if (work->b.n >= UINT32_MAX / 2 - 5) return CN_ERR_ARGUMENT;
    const struct rel_del rel = {graph, src, type, dst, rel_id, &work->b};
    return run(txn, state, wait, rel_delete_step, &rel, 5 + 2 * (uint32_t)work->b.n);
}

/* ---- named graphs ---- */

/* The next quad of named_graph at or after pos, from KS_GSPO when the graph keeps it, else by a filtered KS_SPOG
 * scan. */
static cn_status next_quad(struct txn *txn, const struct wstate *state, uint64_t graph, uint64_t named_graph,
                           uint64_t spog[4], bool *found)
{
    const bool gspo = (state->options & STORE_GRAPH_INDEX) != 0;
    const uint16_t tag = gspo ? FMT_KS_GSPO : FMT_KS_SPOG;
    struct store_key low, high = {0}, key;
    quad_key(&low, tag, graph, spog);
    if (gspo && named_graph != UINT64_MAX) store_key_ids(&high, tag, (const uint64_t[]){graph, named_graph + 1}, 2);
    for (;;) {
        uint8_t val[STORE_DVAL_MAX];
        uint32_t len = 0;
        bool lob = false;
        CN_TRY(store_first_row(txn, tag, graph, 0, store_key_slice(&low), store_key_slice(&high), &key, val, &len, &lob,
                               found));
        if (!*found) return CN_OK;
        if (key.len != 42) return CN_ERR_CORRUPT_PAGE;
        uint64_t cols[4] = {0};
        for (uint32_t i = 0; i < 32; i++) cols[i / 8] = cols[i / 8] << 8 | key.b[10 + i];
        if (gspo)
            spog[0] = cols[1], spog[1] = cols[2], spog[2] = cols[3], spog[3] = cols[0];
        else
            memcpy(spog, cols, sizeof cols);
        if (spog[3] == named_graph) return CN_OK;
        low = key;
        low.b[low.len++] = 0;
    }
}

/* Deletes every quad of named_graph, one quad change at a time: v[2] whether one is in progress, v[3..6] it, v[7..12]
 * its change state. */
static cn_status graph_quads_delete(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait, uint64_t graph,
                                    uint64_t named_graph)
{
    for (;;) {
        if (state->v[2] == 0) {
            uint64_t spog[4] = {state->v[3], state->v[4], state->v[5], named_graph};
            bool found = false;
            CN_TRY(next_quad(txn, state, graph, named_graph, spog, &found));
            if (!found) return CN_OK;
            memcpy(state->v + 3, spog, sizeof spog);
            memset(state->v + 7, 0, 6 * sizeof state->v[0]);
            state->v[2] = 1;
        }
        struct store_wstate sub = {0};
        struct wstate *inner = (struct wstate *)sub.opaque;
        inner->done = (uint32_t)state->v[7];
        inner->appended = (uint32_t)state->v[8];
        inner->v[0] = state->v[9];
        inner->v[2] = state->v[10];
        inner->flag = state->v[11] != 0;
        inner->started = state->v[12] != 0;
        inner->catalog = state->catalog;
        inner->options = state->options;
        bool existed = false;
        const cn_status status = store_quad_del(txn, &sub, wait, graph, state->v + 3, &existed);
        state->v[7] = inner->done;
        state->v[8] = inner->appended;
        state->v[9] = inner->v[0];
        state->v[10] = inner->v[2];
        state->v[11] = inner->flag;
        state->v[12] = inner->started;
        CN_TRY(status);
        state->v[2] = 0;
    }
}

struct graph_row {
    uint64_t graph, g;
    uint8_t action;
};

/* The row (none for CLEAR), then for DROP and CLEAR the check of g's quads: another writer's quad there, active or
 * committed after S, conflicts (07-mvcc.md). Without GSPO no range holds g's quads alone, so it checks the
 * instance's SPOG. */
static cn_status graph_row_step(const struct txn *, const struct wstate *state, const void *arg, uint32_t idx,
                                struct step *step)
{
    const struct graph_row *ref = arg;
    if (idx == 1) {
        if ((state->options & STORE_GRAPH_INDEX) != 0)
            store_key_ids(&step->key, FMT_KS_GSPO, (const uint64_t[]){ref->graph, ref->g}, 2);
        else
            store_key_ids(&step->key, FMT_KS_SPOG, (const uint64_t[]){ref->graph}, 1);
        step_check(step);
        return CN_OK;
    }
    if (ref->action == STORE_GRAPH_CLEAR) {
        step_skip(step);
        return CN_OK;
    }
    store_key_ids(&step->key, FMT_KS_GRAPHS, (const uint64_t[]){ref->graph, ref->g}, 2);
    uint8_t row[FMT_GRAPHS_ROW_BYTES];
    base_wcursor out = {row, row + sizeof row};
    const struct fmt_graphs_row grow = {
        .generation = state->v[1], .flags = (uint8_t)state->v[0], .catalog_id = state->catalog};
    CN_ASSERT(fmt_graphs_row_encode(&grow, &out));
    step_put(step, row, sizeof row);
    return CN_OK;
}

cn_status store_named_graph_op(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                               uint64_t named_graph, uint8_t action, bool silent)
{
    if (action < STORE_GRAPH_CREATE || action > STORE_GRAPH_DROP || (named_graph == 0 && action != STORE_GRAPH_CLEAR))
        return CN_ERR_ARGUMENT;
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        CN_TRY(graph_start(txn, state, graph));
        struct fmt_graphs_row row = {0};
        bool listed = named_graph == 0;
        if (named_graph != 0) CN_TRY(graphs_row(txn, graph, named_graph, &row, &listed));
        int64_t quads = 0;
        CN_TRY(store_stat_read(txn, graph, STAT_QUADS, (const uint64_t[]){0, named_graph, 0}, &quads));
        listed = listed && (row.flags & FMT_GRAPHS_DROPPED) == 0;
        const bool exists = named_graph == 0 || (listed && ((row.flags & FMT_GRAPHS_EXPLICIT) != 0 || quads > 0));
        if (action == STORE_GRAPH_CREATE ? exists : !exists) {
            if (silent) return CN_OK;
            return action == STORE_GRAPH_CREATE ? CN_ERR_SEMANTIC : CN_ERR_ENTITY_NOT_FOUND;
        }
        // CREATE moves past the newest generation, dropped or not; DROP keeps it, so an insert conflicts on the row.
        state->v[0] = action == STORE_GRAPH_CREATE ? FMT_GRAPHS_EXPLICIT : FMT_GRAPHS_DROPPED;
        state->v[1] = action == STORE_GRAPH_CREATE ? row.generation + 1 : row.generation;
        state->started = true;
    }
    if (action != STORE_GRAPH_CREATE) CN_TRY(graph_quads_delete(txn, state, wait, graph, named_graph));
    const struct graph_row ref = {graph, named_graph, action};
    return run(txn, state, wait, graph_row_step, &ref, action == STORE_GRAPH_CREATE ? 1 : 2);
}

/* ---- graph instances ---- */

/* v[0] the name id, v[1] the options, v[2] the model, v[3] the instance replaced (0: none); steps: the descriptor, the
 * new instance's KS_GRAPHS row, then the old one's marked dead for the purge (05-tree.md). */
struct replace {
    uint64_t new_graph;
};

static cn_status replace_step(const struct txn *, const struct wstate *state, const void *arg, uint32_t idx,
                              struct step *step)
{
    const struct replace *rep = arg;
    if (idx == 0) {
        store_key_tag(&step->key, FMT_KS_CATALOG);
        store_key_u8(&step->key, CAT_GRAPH);
        store_key_u64(&step->key, state->v[0]);
        if (rep->new_graph == 0) {
            step_del(step);
            return CN_OK;
        }
        // A descriptor is a bytes value: state, then name id, instance, options and model.
        uint8_t body[1 + STORE_GRAPH_DESC_BYTES], val[16 + sizeof body];
        base_wcursor out = {body, body + sizeof body};
        CN_ASSERT(base_wr_u8(&out, 0) && base_wr_u64le(&out, state->v[0]) && base_wr_u64le(&out, rep->new_graph) &&
                  base_wr_u64le(&out, state->v[1]) && base_wr_u8(&out, (uint8_t)state->v[2]));
        struct buf_sink buf = {{buf_write}, val, 0, sizeof val};
        CN_ASSERT(val_encode(&(const val_ref){.tag = FMT_TAG_BYTES, .u.s = {body, sizeof body}}, &buf.sink) == CN_OK);
        step_put(step, val, buf.len);
        return CN_OK;
    }
    const bool dead = idx == 2 || rep->new_graph == 0;
    store_key_ids(&step->key, FMT_KS_GRAPHS, (const uint64_t[]){dead ? state->v[3] : rep->new_graph, 0}, 2);
    uint8_t row[FMT_GRAPHS_ROW_BYTES];
    base_wcursor out = {row, row + sizeof row};
    const struct fmt_graphs_row grow = {.flags = dead ? FMT_GRAPHS_DROPPED : 0, .catalog_id = state->v[0]};
    CN_ASSERT(fmt_graphs_row_encode(&grow, &out));
    step_put(step, row, sizeof row);
    return CN_OK;
}

cn_status store_graph_replace(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                              const struct base_src *name, uint64_t new_graph)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!state->started) {
        bool found = false;
        uint64_t id = 0;
        CN_TRY(store_name_find(txn, FMT_NAME_GRAPH, name, &found, &id));
        if (!found && new_graph == 0) return CN_ERR_ENTITY_NOT_FOUND;
        if (!found) {
            const struct store_name gname = {.kind = FMT_NAME_GRAPH, .body = *name};
            CN_TRY(store_intern_name(txn, wst, wait, &gname, &id));
        }
        struct cat_entry entry;
        const cn_status status = store_catalog_get(txn, CAT_GRAPH, id, &entry);
        if (status == CN_ERR_ENTITY_NOT_FOUND && new_graph == 0) return status;
        if (status != CN_ERR_ENTITY_NOT_FOUND) CN_TRY(status);
        memset(state, 0, sizeof *state);
        state->v[0] = id;
        state->v[2] = STORE_MODEL_LPG;
        if (status == CN_OK) {
            if (entry.len < STORE_GRAPH_DESC_BYTES) return CN_ERR_CORRUPT_PAGE;
            state->v[1] |= base_le64(entry.body + 16);
            state->v[3] |= base_le64(entry.body + 8);
            state->v[2] = entry.body[24];
            if (state->v[3] == new_graph) state->v[3] = 0;
        }
        state->started = true;
    }
    const struct replace rep = {new_graph};
    return run(txn, state, wait, replace_step, &rep, 1 + (new_graph != 0 ? 1u : 0u) + (state->v[3] != 0 ? 1u : 0u));
}

cn_status store_graph_changed(struct txn *txn, uint64_t graph, bool *changed)
{
    *changed = false;
    struct store_key kbuf;
    store_key_ids(&kbuf, FMT_KS_GRAPHS, (const uint64_t[]){graph, 0}, 2);
    uint8_t val[STORE_DVAL_MAX];
    uint32_t len = 0;
    bool lob = false, found = false;
    CN_TRY(store_point_read(txn, FMT_KS_GRAPHS, graph, 0, store_key_slice(&kbuf), val, &len, &lob, &found));
    struct fmt_graphs_row row;
    base_cursor cur = {val, val + len};
    if (!found) return CN_ERR_ENTITY_NOT_FOUND;
    if (lob || !fmt_graphs_row_decode(&cur, &row) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    store_key_tag(&kbuf, FMT_KS_CATALOG);
    store_key_u8(&kbuf, CAT_GRAPH);
    store_key_u64(&kbuf, row.catalog_id);
    const struct txn_env *env = txn_env(txn);
    struct scratch *scr = scratch_of(txn);
    const cn_slice prefix = store_key_slice(&kbuf);
    const uint64_t own = txn_id(txn);
    cn_status status = bt_group_first(&scr->cur, env->pool, env->sm, txn_view(txn)->delta, prefix);
    for (; status == CN_OK && !*changed; status = bt_group_next(&scr->cur, prefix)) {
        cn_slice key, value, logical;
        uint64_t writer = 0;
        uint32_t stmt = 0;
        status = bt_entry(&scr->cur, &key, &value, &lob);
        if (status != CN_OK) break;
        if (!store_suffix_split(key, &logical, &writer, &stmt)) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        if (writer == own) continue;
        struct txn_status tstat;
        status = txn_status_get(txn, writer, false, &tstat);
        if (status != CN_OK) break;
        *changed = tstat.state == TXN_COMMITTED && tstat.csn > txn_snapshot(txn);
    }
    bt_cursor_close(&scr->cur);
    return status == CN_EOF || (status == CN_OK && *changed) ? CN_OK : status;
}

/* ---- per-row rules ---- */

/* A constraint's catalog ids has no name of its own, so the diagnostics name it by its id. */
/* The constraint's catalog id is the id of its name, so the error names it as the user wrote it. */
static cn_status constraint_fail(struct txn *txn, struct base_error *err, uint64_t id)
{
    uint8_t name[BASE_DIAG_NAME_BYTES + 1];
    uint32_t n = 0;
    uint64_t len = 0;
    CN_TRY(store_name_prefix(txn, FMT_NAME_SCHEMA, id, name, sizeof name, &n, &len));
    base_error_set(err, CN_ERR_CONSTRAINT, 0, "constraint violated");
    base_error_set_diag(err, CN_DIAG_OTHER, (cn_slice){name, n});
    return CN_ERR_CONSTRAINT;
}

static cn_status src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t want, uint32_t *got)
{
    *got = 0;
    while (*got < want && off + *got < src->len) {
        uint32_t n = 0;
        CN_TRY(src->read_at(src, off + *got, dst + *got, want - *got, &n));
        if (n == 0) return CN_ERR_IO;
        *got += n;
    }
    return CN_OK;
}

/* The after-image's entry of prop: whether it has one, and its value tag; CN_ERR_ARGUMENT for keys out of order. */
static cn_status image_find(const struct base_src *image, uint64_t prop, bool *found, uint8_t *tag)
{
    uint8_t buf[8 + 2 * 10 + 1 + FMT_HEAD_FIXED_MASK];
    uint64_t last = 0;
    *found = false;
    for (uint64_t off = 8; off < image->len;) {
        uint32_t got = 0;
        CN_TRY(src_read(image, off, buf, sizeof buf, &got));
        base_cursor cursor = {buf, buf + got};
        uint64_t key = 0;
        struct fmt_value_head head;
        if (!base_rd_u64le(&cursor, &key) || !fmt_value_head_decode(&cursor, &head) || (off > 8 && key <= last))
            return CN_ERR_ARGUMENT;
        if (key >= prop) {
            *found = key == prop;
            *tag = head.tag;
            return CN_OK;
        }
        const uint16_t layout = fmt_value_head_layout(head.tag);
        off += (uint64_t)(cursor.p - buf) + ((layout & FMT_HEAD_BYTE_LEN) != 0 ? head.byte_len
                                             : (layout & FMT_HEAD_COUNT) != 0  ? head.count
                                                                               : 0);
        last = key;
    }
    return CN_OK;
}

cn_status store_check_row(struct txn *txn, const struct store_owner *owner, const struct base_src *after_image,
                          struct base_error *err)
{
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    if (!rel && owner->kind != FMT_TAG_NODE) return CN_ERR_ARGUMENT;
    uint8_t buf[8];
    uint32_t got = 0;
    CN_TRY(src_read(after_image, 0, buf, 8, &got));
    if (got != 8) return CN_ERR_ARGUMENT;
    uint64_t labels = 0;
    labels |= base_le64(buf);
    // A walk to past every key checks the whole image's order once.
    bool found = false;
    uint8_t tag = 0;
    CN_TRY(image_find(after_image, UINT64_MAX, &found, &tag));
    struct store_set *label_ids = &node_work(txn)->a;
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, rel ? 0 : labels, label_ids));
    struct store_cat_cursor cur;
    struct cat_entry entry;
    store_constraints_open(txn, owner->graph, &cur);
    cn_status status;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        if (entry.kind != CAT_CONSTRAINT) continue;
        struct cat_constraint con;
        CN_TRY(store_cat_constraint_decode(&entry, &con));
        if (con.element != (rel ? CAT_ELEM_REL : CAT_ELEM_NODE)) continue;
        bool labeled = rel && con.label == labels;
        if (!rel) CN_TRY(set_has(txn, label_ids, con.label, &labeled));
        if (!labeled) continue;
        const bool presence = con.kind == CAT_CONSTRAINT_NOT_NULL || con.kind == CAT_CONSTRAINT_NODE_KEY;
        if (!presence && con.kind != CAT_CONSTRAINT_TYPE) continue;
        for (uint32_t j = 0; j < con.n_props; j++) {
            CN_TRY(image_find(after_image, con.props[j], &found, &tag));
            if (presence && (!found || tag == FMT_TAG_NULL)) return constraint_fail(txn, err, con.id);
            if (con.kind == CAT_CONSTRAINT_TYPE && found && (con.spec.len < 1 || tag != con.spec.ptr[0]))
                return constraint_fail(txn, err, con.id);
        }
    }
    return status == CN_EOF ? CN_OK : status;
}

/* ---- dictionary rows (07-mvcc.md "Dictionary interning"; the requests are store_intern.c's) ---- */

/* The entry being written: its value inline, or the large value in lob. */
struct intern_entry {
    struct store_key names;
    uint64_t id;
    uint8_t kind;
    const uint8_t *value;
    uint32_t len;
    const struct store_dict_lob *lob;
};

static cn_status intern_step(const struct txn *, const struct wstate *, const void *arg, uint32_t idx,
                             struct step *step)
{
    const struct intern_entry *entry = arg;
    if (idx == 0) {
        store_key_bytes(&step->key, store_key_slice(&entry->names));
        uint8_t bytes[8];
        for (uint32_t i = 0; i < 8; i++) bytes[i] = (uint8_t)(entry->id >> (8 * i));
        step_put(step, bytes, 8);
        return CN_OK;
    }
    store_key_tag(&step->key, FMT_KS_NAMEID);
    store_key_u8(&step->key, entry->kind);
    store_key_u64(&step->key, entry->id);
    if (entry->lob == nullptr)
        step_put(step, entry->value, entry->len);
    else
        step_lob(step, entry->lob);
    return CN_OK;
}

/* A large value's content: up to 32 bytes given first, then rest from rest_off on. */
struct joined {
    uint8_t pre[32];
    uint32_t pre_len;
    const struct base_src *rest;
    uint64_t rest_off;
};

static cn_status joined_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct joined *join = src->ctx;
    *n = (uint32_t)(src->len - off < cap ? src->len - off : cap);
    uint32_t done = 0;
    if (off < join->pre_len) {
        done = join->pre_len - (uint32_t)off < *n ? join->pre_len - (uint32_t)off : *n;
        memcpy(dst, join->pre + off, done);
    }
    if (done < *n)
        CN_TRY(store_src_read(join->rest, off + done - join->pre_len + join->rest_off, dst + done, *n - done));
    return CN_OK;
}

static struct base_src joined_src(struct joined *join)
{
    return (struct base_src){join->pre_len + join->rest->len - join->rest_off, joined_read, join};
}

/* The large value under a fresh staging owner, which the edit installing its entry publishes. */
static cn_status lob_put(const struct txn *sys, struct sch_wait_desc *wait, const struct run_ctx *ctx,
                         struct store_dict_lob *lob, uint8_t inner_tag, const struct base_src *content)
{
    const struct txn_env *env = txn_env(sys);
    if (!lob->writer.started && lob->pos == 0) {
        lob->owner = txn_counter_next(((struct store *)env->store)->mgr, FMT_SEQ_STAGING_OWNER);
        const struct lob_target target = {.ctx = ctx, .meta = env->meta, .sm = env->sm, .owner = lob->owner};
        CN_TRY(lob_write_begin(&lob->writer, &target, inner_tag));
    }
    uint8_t chunk[1024];
    cn_status status = CN_OK;
    while (status == CN_OK && lob->pos < content->len) {
        // A write that waited is given the same bytes again.
        const uint32_t n = (uint32_t)(content->len - lob->pos < sizeof chunk ? content->len - lob->pos : sizeof chunk);
        status = store_src_read(content, lob->pos, chunk, n);
        if (status == CN_OK) status = lob_write(&lob->writer, (cn_slice){chunk, n});
        if (status == CN_OK) lob->pos += n;
    }
    if (status == CN_OK) status = lob_write_end(&lob->writer, &lob->loc);
    if (status == CN_WAIT) {
        *wait = lob->writer.wait;
        return CN_WAIT;
    }
    if (status != CN_OK) {
        lob_write_abort(&lob->writer);
        return status;
    }
    lob->ended = true;
    return CN_OK;
}

cn_status store_dict_put(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                         const struct run_ctx *ctx, struct store_dict_lob *lob, const struct store_name *name,
                         const struct store_key *names, uint64_t id)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    uint8_t head[STORE_NAME_HEAD];
    const uint32_t head_len = store_name_head(name, head);
    struct intern_entry entry = {.names = *names, .id = id, .kind = name->kind};
    uint8_t value[FMT_INLINE_VALUE_MAX];
    if (head_len + name->body.len <= FMT_INLINE_VALUE_MAX) {
        CN_TRY(store_name_bytes(name, head, head_len, 0, value, head_len + (uint32_t)name->body.len));
        entry.value = value;
        entry.len = head_len + (uint32_t)name->body.len;
    } else {
        if (lob == nullptr) return CN_ERR_ARGUMENT;
        // A large value's content is its encoding after the tag.
        struct joined join = {.pre_len = head_len - 1, .rest = &name->body};
        memcpy(join.pre, head + 1, head_len - 1);
        const struct base_src content = joined_src(&join);
        if (!lob->ended) CN_TRY(lob_put(sys, wait, ctx, lob, head[0], &content));
        entry.lob = lob;
    }
    return run(sys, state, wait, intern_step, &entry, 2);
}

/* row 0 the dictionary key's value, row 1 KS_ID2TERM's; each inline or the large value in lob. */
struct term_entry {
    const struct store_dict *dict;
    const struct store_key *key;
    uint64_t id;
    const uint8_t *val;
    uint32_t len;
    const struct store_dict_lob *lob;
};

static cn_status term_step(const struct txn *, const struct wstate *, const void *arg, uint32_t idx, struct step *step)
{
    const struct term_entry *entry = arg;
    const bool dict_row = idx == 0 && entry->dict->keyspace == FMT_KS_TERM2ID;
    if (idx == 0)
        store_key_bytes(&step->key, store_key_slice(entry->key));
    else
        store_key_ids(&step->key, FMT_KS_ID2TERM, (const uint64_t[]){entry->dict->graph, entry->id}, 2);
    if (dict_row) {
        uint8_t val[8];
        for (uint32_t i = 0; i < 8; i++) val[i] = (uint8_t)(entry->id >> (8 * i));
        step_put(step, val, 8);
    } else if (entry->lob != nullptr) {
        step_lob(step, entry->lob);
    } else {
        step_put(step, entry->val, entry->len);
    }
    return CN_OK;
}

cn_status store_term_put(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                         const struct run_ctx *ctx, struct store_dict_lob *lob, const struct store_dict *dict,
                         const struct store_key *key, uint64_t id, const struct base_src *encoding)
{
    if (encoding->len == 0) return CN_ERR_ARGUMENT;
    struct wstate *state = (struct wstate *)wst->opaque;
    const bool is_ft = dict->keyspace == FMT_KS_FT_TERM;
    // A cut full-text key keeps the whole term after the id (04-format.md).
    const bool keep = !is_ft || key->len > 2 + 16 + FMT_KEY_CUT_PREFIX;
    uint8_t val[FMT_INLINE_VALUE_MAX];
    struct joined join = {.rest = encoding};
    if (is_ft) {
        for (uint32_t i = 0; i < 8; i++) join.pre[i] = (uint8_t)(id >> (8 * i));
        join.pre_len = 8;
    }
    if (!keep) join.rest_off = encoding->len;
    const struct base_src value = joined_src(&join);
    struct term_entry entry = {dict, key, id, val, (uint32_t)value.len, nullptr};
    if (value.len <= FMT_INLINE_VALUE_MAX) {
        CN_TRY(store_src_read(&value, 0, val, (uint32_t)value.len));
    } else {
        if (lob == nullptr) return CN_ERR_ARGUMENT;
        if (!lob->ended) {
            if (is_ft) {
                // Past the inline limit the entry is a bytes value whose body is its inline form.
                struct joined bytes = {.rest = &value};
                base_wcursor out = {bytes.pre, bytes.pre + sizeof bytes.pre};
                const struct fmt_value_head head = {.tag = FMT_TAG_BYTES, .count = value.len};
                CN_ASSERT(fmt_value_head_encode(&head, &out));
                bytes.pre_len = (uint32_t)(out.p - bytes.pre) - 1;
                memmove(bytes.pre, bytes.pre + 1, bytes.pre_len);
                const struct base_src content = joined_src(&bytes);
                CN_TRY(lob_put(sys, wait, ctx, lob, FMT_TAG_BYTES, &content));
            } else {
                struct joined content_join = {.rest = encoding, .rest_off = 1};
                const struct base_src content = joined_src(&content_join);
                uint8_t tag = 0;
                CN_TRY(store_src_read(encoding, 0, &tag, 1));
                CN_TRY(lob_put(sys, wait, ctx, lob, tag, &content));
            }
        }
        entry.lob = lob;
    }
    return run(sys, state, wait, term_step, &entry, is_ft ? 1 : 2);
}

/* ---- properties ---- */

/* v[0] the new property set, v[1] the node's label set, v[2] the PROP_ bits, v[3] the next index told of the change. */
enum : uint64_t { PROP_EXISTED = 1, PROP_AFTER = 2, PROP_NAMED = 4 };

struct prop_change {
    const struct store_owner *o;
    uint64_t prop;
    const uint8_t *val;
    uint32_t len;
    const struct store_dict_lob *lob; /* a large value's database copy, else null */
};

static bool prop_count(const struct wstate *state)
{
    return ((state->v[2] & PROP_EXISTED) != 0) != ((state->v[2] & PROP_AFTER) != 0);
}

/* The record is the common owner key of this write, a coverage change and a delete (07-mvcc.md), so it is rewritten
 * when a definition of the graph names the property, and whenever the property set changes. */
static bool prop_record(const struct wstate *state)
{
    return (state->v[2] & PROP_NAMED) != 0 || prop_count(state);
}

static cn_status prop_step(const struct txn *, const struct wstate *state, const void *arg, uint32_t idx,
                           struct step *step)
{
    const struct prop_change *chg = arg;
    const struct store_owner *owner = chg->o;
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    const bool after = (state->v[2] & PROP_AFTER) != 0;
    if (idx == 0) {
        store_key_ids(&step->key, rel ? FMT_KS_EPROP : FMT_KS_NPROP,
                      (const uint64_t[]){owner->graph, chg->prop, rel ? owner->rel_id : owner->node}, 3);
        if (!after) {
            step_del(step);
        } else if (chg->lob == nullptr) {
            step_put(step, chg->val, chg->len);
        } else {
            step_lob(step, chg->lob);
        }
        return CN_OK;
    }
    if (idx == 1 && prop_record(state)) {
        uint8_t row[16];
        base_wcursor out = {row, row + sizeof row};
        if (rel) {
            store_key_ids(&step->key, FMT_KS_OUT,
                          (const uint64_t[]){owner->graph, owner->node, owner->type, owner->dst, owner->rel_id}, 5);
            CN_ASSERT(base_wr_u64le(&out, state->v[0]));
        } else {
            store_key_ids(&step->key, FMT_KS_NODE, (const uint64_t[]){owner->graph, owner->node}, 2);
            CN_ASSERT(fmt_node_row_encode(&(const struct fmt_node_row){state->v[1], state->v[0]}, &out));
        }
        step_put(step, row, (uint32_t)(out.p - row));
        return CN_OK;
    }
    stat_key(&step->key, owner->graph, STAT_PROP_VALUES, chg->prop, rel ? 2 : 1);
    step_add(step, after ? 1 : -1);
    return CN_OK;
}

/* The owner's property set and label set at the view; CN_ERR_ENTITY_NOT_FOUND when it is not visible. */
static cn_status owner_sets(struct txn *txn, const struct store_owner *owner, uint64_t *props, uint64_t *labels)
{
    bool found = false;
    *labels = 0;
    if (owner->kind == FMT_TAG_RELATIONSHIP) {
        CN_TRY(store_rel_props(txn, owner, &found, props));
    } else {
        struct fmt_node_row row;
        CN_TRY(store_node_row(txn, owner->graph, owner->node, &found, &row));
        *props = row.prop_set;
        *labels = row.label_set;
    }
    return found ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
}

/* Whether any declared definition of the graph names prop. */
static cn_status prop_named(struct txn *txn, uint64_t graph, uint64_t prop, bool *named)
{
    struct store_cat_cursor cur;
    struct cat_entry entry;
    store_constraints_open(txn, graph, &cur);
    *named = false;
    cn_status status = CN_OK;
    while (!*named && (status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        uint64_t props[CAT_PROPS_MAX];
        uint8_t n = 0;
        CN_TRY(store_cat_props(&entry, props, &n));
        *named = has(props, n, prop);
    }
    return *named || status == CN_EOF ? CN_OK : status;
}

struct install_batch {
    struct bt_update items[STORE_UPDATE_ROWS];
    uint8_t keys[STORE_UPDATE_ROWS][42 + FMT_VERSION_SUFFIX_BYTES];
    uint8_t values[STORE_UPDATE_ROWS][10];
};

static struct install_batch *batch_of(struct txn *txn)
{
    static_assert(sizeof(struct scratch) + sizeof(struct install_batch) <= MEM_SLAB_BYTES - STORE_WORK_BYTES);
    return (struct install_batch *)(scratch_of(txn) + 1);
}

static void batch_item(struct txn *txn, struct install_batch *batch, uint32_t i, const struct store_key *key,
                       uint32_t bytes)
{
    CN_ASSERT(key->len <= 42);
    memcpy(batch->keys[i], key->b, key->len);
    txn_suffix(batch->keys[i] + key->len, txn_id(txn), txn_stmt(txn));
    batch->items[i] = (struct bt_update){{batch->keys[i], key->len + FMT_VERSION_SUFFIX_BYTES},
                                        {batch->values[i], bytes}};
}

static cn_status batch_install(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait,
                               struct install_batch *batch, uint32_t n)
{
    const struct txn_env *env = txn_env(txn);
    struct txn_mgr *mgr = ((struct store *)env->store)->mgr;
    struct scratch *scr = scratch_of(txn);
    uint32_t guards[STORE_UPDATE_ROWS];
    bool prepared = false;
    for (uint32_t i = 0; i < n; i++) {
        cn_slice key = batch->items[i].key, value = batch->items[i].value;
        key.len -= FMT_VERSION_SUFFIX_BYTES;
        if (state->appended == i) {
            bool del = value.ptr[0] == FMT_DELTA_TOMBSTONE;
            CN_TRY(txn_redo_append(txn, del ? FMT_REC_DEL : FMT_REC_PUT, key,
                                   (cn_slice){value.ptr + 1, value.len - 1}, false, 0));
            state->appended++;
        }
    }
    while (state->done < n) {
        CN_TRY(sch_edit_begin(env->sch, env->gate, wait));
        memset(&scr->edit, 0, sizeof scr->edit);
        uint32_t pages = bt_op_pages(txn_view(txn)->delta, env->sm), done = 0;
        cn_status status = sm_reserve_pages(env->sm, &scr->edit, pages, SM_ORDINARY);
        if (status == CN_OK) {
            uint64_t aborted = 0;
            bool solo = txn_guard_solo(txn, &aborted);
            if (!solo) {
                if (!prepared) {
                    for (uint32_t i = 0; i < n; i++) {
                        cn_slice key = batch->items[i].key;
                        key.len -= FMT_VERSION_SUFFIX_BYTES;
                        uint32_t guard = txn_guard_index(mgr, key), j = i;
                        while (j && guard < guards[j - 1]) {
                            guards[j] = guards[j - 1];
                            j--;
                        }
                        guards[j] = guard;
                    }
                    prepared = true;
                }
                txn_key_guard_n(mgr, guards, n);
            }
            // An in-place leaf merge consumes no reservation. Keep the guards up to a split, COW or miss.
            do {
                struct bt_update *items = batch->items + state->done;
                status = solo ? bt_put_leaf(env->pool, env->sm, &scr->edit, txn_view(txn)->delta, items,
                                            n - state->done, aborted, &scr->cur, &done)
                              : txn_install_leaf(txn, &scr->edit, &scr->cur, items, n - state->done, &done);
                if (status != CN_OK) break;
                state->done += done;
            } while (state->done < n && !sm_pending_count(&scr->edit) &&
                     scr->edit.reserved >= bt_op_pages(txn_view(txn)->delta, env->sm));
            if (solo) txn_unguard_solo(mgr);
            else txn_key_unguard_n(mgr, guards, n);
            if (status == CN_OK && sm_pending_count(&scr->edit))
                status = bt_meta_flush_frees(env->meta, env->sm, &scr->edit);
        }
        sm_unreserve_pages(env->sm, &scr->edit);
        sch_edit_end(env->sch, env->gate);
        if (status == CN_MISS) {
            CN_TRY(txn_miss_wait(txn, &scr->cur));
        } else {
            bt_cursor_close(&scr->cur);
            CN_TRY(status);
        }
    }
    return CN_OK;
}

static cn_status plain_edges(struct txn *txn, uint64_t graph, const struct store_stmt *stmt, bool *eligible)
{
    *eligible = false;
    for (uint32_t i = 0; i < stmt->n; i++)
        if (stmt->entries[i].index->element == CAT_ELEM_REL) return CN_OK;
    struct store_cat_cursor cur;
    struct cat_entry entry;
    store_constraints_open(txn, graph, &cur);
    cn_status status;
    while ((status = store_constraints_next(txn, &cur, &entry)) == CN_OK) {
        struct key_def def;
        bool keyed;
        CN_TRY(key_def_of(&entry, &def, &keyed));
        if (keyed && def.element == CAT_ELEM_REL) return CN_OK;
    }
    if (status != CN_EOF) return status;
    *eligible = true;
    return CN_OK;
}

static cn_status delete_index(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait, uint64_t graph,
                              const uint64_t (*rel)[4], uint32_t n, uint16_t tag)
{
    struct install_batch *batch = batch_of(txn);
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t *r = rel[i];
        struct store_key key;
        if (tag == FMT_KS_OUT) store_key_ids(&key, tag, (const uint64_t[]){graph, r[0], r[1], r[2], r[3]}, 5);
        if (tag == FMT_KS_IN) store_key_ids(&key, tag, (const uint64_t[]){graph, r[2], r[1], r[0], r[3]}, 5);
        if (tag == FMT_KS_RTYPE) store_key_ids(&key, tag, (const uint64_t[]){graph, r[1], r[0], r[3]}, 4);
        batch->values[i][0] = FMT_DELTA_TOMBSTONE;
        batch_item(txn, batch, i, &key, 1);
        struct bt_update item = batch->items[i];
        uint32_t j = i;
        while (j && memcmp(batch->items[j - 1].key.ptr, item.key.ptr, key.len) > 0) {
            batch->items[j] = batch->items[j - 1];
            j--;
        }
        batch->items[j] = item;
    }
    return batch_install(txn, state, wait, batch, n);
}

static cn_status detach_batch(struct txn *txn, struct wstate *state, struct sch_wait_desc *wait, uint64_t graph,
                              uint64_t node, bool *found)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    struct store_incidents local;
    struct store_incidents *group = stmt ? &stmt->incidents : &local;
    uint64_t *after = state->v + 2;
    if (!state->v[18]) {
        CN_TRY(store_incidents(txn, graph, node, after, group));
        if (!group->n) return CN_OK;
        *found = true;
        memcpy(after, group->rel[0], sizeof group->rel[0]);
        if (!stmt || group->n < 2 || store_test_install_waits) return CN_OK;
        bool eligible;
        CN_TRY(plain_edges(txn, graph, stmt, &eligible));
        if (!eligible) return CN_OK;
        // The outgoing scan has already read the property sets. A nonempty one goes through the single-edge path.
        for (uint32_t i = 0; after[4] == FMT_KS_IN && i < group->n; i++) {
            uint64_t *r = group->rel[i];
            struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP, .graph = graph, .node = r[0], .type = r[1],
                                        .dst = r[2], .rel_id = r[3]};
            uint64_t props;
            bool visible;
            CN_TRY(store_rel_props(txn, &owner, &visible, &props));
            if (!visible || props) {
                group->n = i;
                break;
            }
        }
        if (group->n < 2) return CN_OK;
        memset(&group->change, 0, sizeof group->change);
        state->v[18] = 1;
    }
    *found = true;
    struct wstate *sub = (struct wstate *)group->change.opaque;
    for (; group->phase < group->n; group->phase++) {
        const uint64_t *r = group->rel[group->phase];
        const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP, .graph = graph, .node = r[0], .type = r[1],
                                          .dst = r[2], .rel_id = r[3]};
        CN_TRY(pmeta_drop(txn, sub, wait, &owner, STEP_SLOT));
    }
    static const uint16_t tags[] = {FMT_KS_OUT, FMT_KS_IN, FMT_KS_RTYPE};
    for (; group->phase < group->n + 3; group->phase++) {
        CN_TRY(delete_index(txn, sub, wait, graph, group->rel, group->n, tags[group->phase - group->n]));
        memset(sub, 0, sizeof *sub);
    }
    struct scratch *scr = scratch_of(txn);
    for (uint32_t i = sub->done; i < 2; i++) {
        stat_key(&scr->step.key, graph, STAT_RELS, i ? 0 : group->rel[0][1], 0);
        step_add(&scr->step, -(int64_t)group->n);
        scr->step.lob = false;
        CN_TRY(step_run(txn, sub, wait, scr, i));
    }
    memcpy(after, group->rel[group->n - 1], sizeof group->rel[0]);
    return CN_OK;
}

static int edge_order(const void *left, const void *right, const uint8_t order[4])
{
    const uint64_t *a = left, *b = right;
    for (uint32_t i = 0; i < 4; i++) {
        uint8_t j = order[i];
        if (a[j] != b[j]) return a[j] < b[j] ? -1 : 1;
    }
    return 0;
}

static int out_order(const void *a, const void *b) { return edge_order(a, b, (const uint8_t[]){0, 1, 2, 3}); }
static int in_order(const void *a, const void *b) { return edge_order(a, b, (const uint8_t[]){2, 1, 0, 3}); }
static int type_order(const void *a, const void *b) { return edge_order(a, b, (const uint8_t[]){1, 0, 3, 2}); }

static cn_status collect_edges(struct txn *txn, uint64_t graph, struct store_detach *group, uint32_t nodes,
                               struct store_incidents *run)
{
    const struct store_stmt *stmt = *txn_stmt_state(txn);
    const uint8_t *bits = stmt->edge_filter && !stmt->n ? (const void *)stmt->entries : nullptr;
    group->n = group->phase = group->pos = 0;
    struct store_key low;
    store_key_ids(&low, FMT_KS_EPROP, &graph, 1);
    bool properties, lob;
    uint32_t len;
    CN_TRY(store_first_row(txn, FMT_KS_EPROP, graph, 0, store_key_slice(&low), (cn_slice){0}, nullptr,
                           key_work(txn)->scan[0].val, &len, &lob, &properties));
    for (uint32_t i = 0; i < nodes; i++) {
        uint64_t after[5] = {0};
        while (group->n < STORE_DETACH_RELS) {
            CN_TRY(store_incidents(txn, graph, group->nodes[i], after, run));
            if (!run->n) break;
            for (uint32_t j = 0; j < run->n && group->n < STORE_DETACH_RELS; j++) {
                const uint64_t *r = run->rel[j];
                if (properties && (after[4] == FMT_KS_IN || run->n == 1) &&
                    (!bits || (bits[r[3] / 8 % STORE_EDGE_BYTES] & (1u << (r[3] % 8))))) {
                    const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP, .graph = graph, .node = r[0],
                                                       .type = r[1], .dst = r[2], .rel_id = r[3]};
                    uint64_t props;
                    bool found;
                    CN_TRY(store_rel_props(txn, &owner, &found, &props));
                    if (!found || props) {
                        group->complete = false;
                        continue;
                    }
                }
                memcpy(group->rel[group->n++], r, sizeof group->rel[0]);
            }
            if (run->exhausted) {
                if (after[4] == FMT_KS_IN) break;
                // Start IN at the node prefix, without seeking past the last OUT again.
                after[4] = FMT_KS_IN;
                after[0] = after[1] = after[2] = after[3] = 0;
            } else {
                memcpy(after, run->rel[run->n - 1], sizeof run->rel[0]);
            }
        }
    }
    if (group->n == STORE_DETACH_RELS) group->complete = false;
    // Both endpoints can be in this batch, including a self-loop.
    qsort(group->rel, group->n, sizeof group->rel[0], out_order);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < group->n; i++) {
        if (i && !out_order(group->rel[i - 1], group->rel[i])) continue;
        if (i != kept) memcpy(group->rel[kept], group->rel[i], sizeof group->rel[0]);
        kept++;
    }
    group->n = kept;
    return CN_OK;
}

cn_status store_detach_edges(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                             struct store_detach *group, uint32_t nodes)
{
    struct store_stmt *stmt = *txn_stmt_state(txn);
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!nodes || nodes > STORE_DETACH_NODES) return CN_ERR_ARGUMENT;
    if (!state->started) {
        group->complete = false;
        if (!stmt || store_test_install_waits) return CN_OK;
        bool eligible;
        CN_TRY(plain_edges(txn, graph, stmt, &eligible));
        if (!eligible) return CN_OK;
        group->complete = true;
        CN_TRY(collect_edges(txn, graph, group, nodes, &stmt->incidents));
        if (!group->n) {
            group->phase = 3;
            group->pos = 1;
        }
        // A metadata write also versions its owner's record, so the subsequent OUT install detects a racing writer.
        struct store_key low, high;
        store_key_ids(&low, FMT_KS_PMETA, &graph, 1);
        store_key_u8(&low, FMT_TAG_RELATIONSHIP);
        high = low;
        high.b[high.len - 1]++;
        bool found, lob;
        uint32_t len;
        CN_TRY(store_first_row(txn, FMT_KS_PMETA, graph, 0, store_key_slice(&low), store_key_slice(&high),
                               nullptr, key_work(txn)->scan[0].val, &len, &lob, &found));
        if (!found && group->n) group->phase = group->n;
        state->started = true;
    }
    for (; group->phase < group->n; group->phase++) {
        const uint64_t *r = group->rel[group->phase];
        const struct store_owner owner = {.kind = FMT_TAG_RELATIONSHIP, .graph = graph, .node = r[0], .type = r[1],
                                          .dst = r[2], .rel_id = r[3]};
        CN_TRY(pmeta_drop(txn, state, wait, &owner, STEP_SLOT));
    }
    static const uint16_t tags[] = {FMT_KS_OUT, FMT_KS_IN, FMT_KS_RTYPE};
    for (; group->phase < group->n + 3; group->phase++) {
        uint16_t tag = tags[group->phase - group->n];
        if (!group->pos && tag != FMT_KS_OUT)
            qsort(group->rel, group->n, sizeof group->rel[0], tag == FMT_KS_IN ? in_order : type_order);
        while (group->pos < group->n) {
            uint32_t n = group->n - group->pos;
            if (n > STORE_UPDATE_ROWS) n = STORE_UPDATE_ROWS;
            CN_TRY(delete_index(txn, state, wait, graph, group->rel + group->pos, n, tag));
            state->done = state->appended = 0;
            group->pos += n;
        }
        group->pos = 0;
    }
    struct scratch *scr = scratch_of(txn);
    while (group->pos <= group->n) {
        bool total = group->pos == group->n;
        uint64_t type = total ? 0 : group->rel[group->pos][1];
        uint32_t end = group->pos + 1;
        while (end < group->n && group->rel[end][1] == type) end++;
        stat_key(&scr->step.key, graph, STAT_RELS, type, 0);
        step_add(&scr->step, -(int64_t)(total ? group->n : end - group->pos));
        scr->step.lob = false;
        CN_TRY(step_run(txn, state, wait, scr, 0));
        state->done = state->appended = 0;
        group->pos = end;
    }
    if (!group->complete) return CN_OK;
    // Uniform, increasing targets share the step schedule. Stage secondary maintenance before hiding their values.
    if (!state->flag) {
        for (uint32_t i = 0; i < nodes; i++) {
            struct fmt_node_row row;
            bool found;
            CN_TRY(store_node_row(txn, graph, group->nodes[i], &found, &row));
            if (!found || (i && (group->nodes[i - 1] >= group->nodes[i] || row.label_set != state->v[0] ||
                                 row.prop_set != state->v[1]))) {
                group->complete = false;
                return CN_OK;
            }
            state->v[0] = row.label_set;
            state->v[1] = row.prop_set;
        }
        CN_TRY(graph_start(txn, state, graph));
        state->flag = true;
    }
    for (; state->v[2] < nodes; state->v[2]++) {
        CN_TRY(node_depart(txn, state, wait, graph, group->nodes[state->v[2]], state->v[0]));
        state->v[NOTIFY_SLOT] = state->v[NOTIFY_SLOT + 1] = state->v[KEYS_SLOT] = 0;
        state->v[STEP_SLOT] = state->v[STEP_SLOT + 1] = 0;
    }
    struct node_work *work = node_work(txn);
    work->empty = (struct store_set){0};
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, state->v[0], &work->a));
    CN_TRY(store_set_open(txn, FMT_NAME_PROP_SET, state->v[1], &work->b));
    struct node_change chg = {graph, group->nodes[0], {UINT64_MAX, 0}, &work->a, &work->empty, &work->b, true};
    uint32_t steps;
    CN_TRY(node_steps(&chg, &steps));
    for (; state->v[3] < steps - 2; state->v[3]++) {
        struct step *step = &scr->step;
        step->lob = false;
        CN_TRY(node_step(txn, state, &chg, (uint32_t)state->v[3], step));
        if (step->rec == FMT_REC_ADD) {
            step_add(step, -(int64_t)nodes);
            CN_TRY(step_run(txn, state, wait, scr, 0));
        } else {
            struct install_batch *batch = batch_of(txn);
            for (uint32_t i = 0; i < nodes; i++) {
                step->key.len -= 8;
                store_key_u64(&step->key, group->nodes[i]);
                batch->values[i][0] = FMT_DELTA_TOMBSTONE;
                batch_item(txn, batch, i, &step->key, 1);
            }
            CN_TRY(batch_install(txn, state, wait, batch, nodes));
        }
        state->done = state->appended = 0;
    }
    // Tombstones now protect the endpoints from new inserts. Check both directions for earlier racing inserts.
    for (; state->v[4] < nodes; state->v[4]++) {
        chg.node = group->nodes[state->v[4]];
        if (!state->done) state->done = state->appended = steps - 2;
        CN_TRY(run(txn, state, wait, node_step, &chg, steps));
        state->done = state->appended = 0;
    }
    return CN_OK;
}

cn_status store_prop_updates(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t graph,
                             uint64_t prop, struct store_update *rows, uint32_t n, store_update_fn *transform,
                             void *arg)
{
    struct wstate *state = (struct wstate *)wst->opaque;
    if (!n || n > STORE_UPDATE_ROWS) return CN_ERR_ARGUMENT;
    if (!state->started) {
        if (prop == FMT_PROP_USERID || store_test_install_waits) return CN_EOF;
        bool named;
        CN_TRY(prop_named(txn, graph, prop, &named));
        if (named) return CN_EOF;
        struct store_stmt *stmt = *txn_stmt_state(txn);
        for (uint32_t i = 0; stmt && i < stmt->n; i++) {
            const struct cat_index *index = stmt->entries[i].index;
            if (index->graph == graph && has(index->props, index->n_props, prop)) return CN_EOF;
        }
        for (uint32_t i = 1; i < n; i++)
            if (rows[i - 1].node >= rows[i].node) return CN_EOF;
        CN_TRY(store_update_existing(txn, graph, prop, rows, n, transform != nullptr));
        if (transform) CN_TRY(transform(arg, rows, n));
        for (uint32_t i = 0; i < n; i++) {
            if (rows[i].value.tag != FMT_TAG_INTEGER && rows[i].value.tag != FMT_TAG_FLOAT) return CN_EOF;
            CN_TRY(val_check_property(txn_env(txn)->pool, &rows[i].value));
        }
        CN_TRY(graph_start(txn, state, graph));
        state->started = true;
    }
    struct install_batch *batch = batch_of(txn);
    for (uint32_t i = 0; i < n; i++) {
        struct store_key key;
        store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){graph, prop, rows[i].node}, 3);
        const val_ref *value = &rows[i].value;
        batch->values[i][0] = FMT_DELTA_VALUE;
        struct buf_sink buf = {{buf_write}, batch->values[i] + 1, 0, sizeof batch->values[i] - 1};
        CN_TRY(val_encode(value, &buf.sink));
        batch_item(txn, batch, i, &key, buf.len + 1);
    }
    CN_TRY(batch_install(txn, state, wait, batch, n));
    return run(txn, state, wait, nullptr, nullptr, n);
}

/* Whether the registered index covers prop of the owner, whose label set is labels. */
static cn_status covers(const struct txn *txn, const struct cat_index *def, const struct store_owner *owner,
                        uint64_t prop, const struct store_set *labels, bool *out)
{
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    *out = false;
    if (def->graph != owner->graph || def->element != (rel ? CAT_ELEM_REL : CAT_ELEM_NODE)) return CN_OK;
    if (!has(def->props, def->n_props, prop)) return CN_OK;
    if (rel) {
        *out = def->label == owner->type;
        return CN_OK;
    }
    return set_has(txn, labels, def->label, out);
}

/* A property set with prop added or removed, as the list body its interning reads: item k comes from the old set,
 * shifted around pos. */
struct set_edit {
    const struct txn *txn;
    const struct store_set *old;
    uint64_t prop, pos;
    bool add;
};

static cn_status edit_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct set_edit *edit = src->ctx;
    *n = (uint32_t)(src->len - off < cap ? src->len - off : cap);
    uint64_t item = UINT64_MAX, id = 0;
    for (uint32_t i = 0; i < *n; i++) {
        const uint64_t pos = off + i, byte = pos % 9;
        if (pos / 9 != item) {
            item = pos / 9;
            if (edit->add && item == edit->pos)
                id = edit->prop;
            else
                CN_TRY(store_set_at(edit->txn, edit->old,
                                    item < edit->pos ? item
                                    : edit->add      ? item - 1
                                                     : item + 1,
                                    &id));
        }
        dst[i] = byte == 0 ? FMT_TAG_INTEGER : (uint8_t)(id >> (8 * (byte - 1)));
    }
    return CN_OK;
}

cn_status store_change_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint64_t props,
                           uint64_t prop, bool add, uint64_t *out)
{
    struct store_set *keys = &node_work(txn)->a;
    CN_TRY(store_set_open(txn, FMT_NAME_PROP_SET, props, keys));
    struct set_edit edit = {txn, keys, prop, 0, add};
    bool had = false;
    CN_TRY(store_set_find(txn, keys, prop, &edit.pos, &had));
    if (had == add) return CN_ERR_CORRUPT_PAGE;
    const uint64_t count = add ? keys->n + 1 : keys->n - 1;
    const struct store_name name = {.kind = FMT_NAME_PROP_SET, .count = count, .body = {count * 9, edit_read, &edit}};
    *out = 0;
    return count ? store_intern_name(txn, wst, wait, &name, out) : CN_OK;
}

cn_status store_build_value(struct txn *txn, struct store_tree_build *builder, struct sch_wait_desc *wait,
                            cn_slice key, const val_ref *value)
{
    CN_TRY(val_check_property(txn_env(txn)->pool, value));
    if (value->tag == FMT_TAG_LOB_REF)
        return store_tree_build_add(builder, wait, key, (cn_slice){value->u.raw, sizeof(lob_loc)}, true);
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
    struct buf_sink buf = {{buf_write}, bytes, 0, sizeof bytes};
    CN_TRY(val_encode(value, &buf.sink));
    return store_tree_build_add(builder, wait, key, (cn_slice){bytes, buf.len}, false);
}

cn_status store_prop_put(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                         const struct store_owner *owner, uint64_t prop, const val_ref *value)
{
    if (owner->kind != FMT_TAG_NODE && owner->kind != FMT_TAG_RELATIONSHIP) return CN_ERR_ARGUMENT;
    if (prop == FMT_PROP_USERID && value != nullptr && value->tag == FMT_TAG_NULL) return CN_ERR_TYPE;
    struct wstate *state = (struct wstate *)wst->opaque;
    struct store_stmt *stmt = *txn_stmt_state(txn);
    const bool rel = owner->kind == FMT_TAG_RELATIONSHIP;
    uint8_t val[FMT_INLINE_VALUE_MAX];
    struct buf_sink buf = {{buf_write}, val, 0, sizeof val};
    const bool large = value != nullptr && value->tag == FMT_TAG_LOB_REF;
    // The large value's copy is written with the statement's account and kept in its state across waits.
    if (large && stmt == nullptr) return CN_ERR_MISUSE;
    if (value != nullptr && !large) CN_TRY(val_encode(value, &buf.sink));
    struct store_set *labels_set = &node_work(txn)->b;
    bool covered = false;
    if (!state->started) {
        if (value != nullptr) CN_TRY(val_check_property(txn_env(txn)->pool, value));
        // Everything read here is read again on a re-call until the first install, so state holds nothing of it yet;
        // the interning of a new property set is the only wait, and it keeps its own state in wst.
        uint64_t props = 0, labels = 0;
        CN_TRY(owner_sets(txn, owner, &props, &labels));
        struct store_key key;
        store_key_ids(&key, rel ? FMT_KS_EPROP : FMT_KS_NPROP,
                      (const uint64_t[]){owner->graph, prop, rel ? owner->rel_id : owner->node}, 3);
        uint8_t old[STORE_DVAL_MAX];
        uint32_t old_len = 0;
        bool lob = false, existed = false;
        CN_TRY(store_point_read(txn, rel ? FMT_KS_EPROP : FMT_KS_NPROP, owner->graph, 0, store_key_slice(&key), old,
                                &old_len, &lob, &existed));
        if (!existed && value == nullptr) return CN_OK;
        uint64_t new_props = props;
        if (existed != (value != nullptr)) {
            CN_TRY(store_change_set(txn, wst, wait, props, prop, value != nullptr, &new_props));
        }
        bool named = false;
        CN_TRY(prop_named(txn, owner->graph, prop, &named));
        memset(state, 0, sizeof *state);
        CN_TRY(graph_start(txn, state, owner->graph));
        state->v[0] = new_props;
        state->v[1] = labels;
        state->v[2] = (existed ? PROP_EXISTED : 0) | (value != nullptr ? PROP_AFTER : 0) | (named ? PROP_NAMED : 0);
        if (stmt != nullptr) {
            lob_write_abort(&stmt->lob.writer);
            memset(&stmt->lob, 0, sizeof stmt->lob);
            stmt->old_len = existed ? old_len : 0;
            stmt->old_lob = existed && lob;
            memcpy(stmt->old, old, stmt->old_len);
            CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, rel ? 0 : labels, labels_set));
            for (uint32_t i = 0; i < stmt->n; i++) {
                struct store_stmt_index *ent = &stmt->entries[i];
                CN_TRY(covers(txn, ent->index, owner, prop, labels_set, &covered));
                if (!covered) continue;
                memset(&ent->prep, 0, sizeof ent->prep);
                CN_TRY(store_index_ops(ent->kind)->prepare(txn, ent->index, value, &ent->state, wait, &ent->prep));
            }
        }
        state->started = true;
    }
    if (large && !stmt->lob.ended) CN_TRY(stmt_lob_write(txn, wait, stmt, value));
    const struct prop_change chg = {owner, prop, val, buf.len, large ? &stmt->lob : nullptr};
    CN_TRY(run(txn, state, wait, prop_step, &chg, 1 + (prop_record(state) ? 1u : 0u) + (prop_count(state) ? 1u : 0u)));
    struct key_change chg_keys = {
        .owner = owner, .before = state->v[1], .after = state->v[1], .prop = prop, .new_v = value, .prop_change = true};
    if (stmt == nullptr && prop == FMT_PROP_USERID) return CN_ERR_MISUSE;
    if (stmt == nullptr) return keys_change(txn, state, wait, &chg_keys, KEYS_SLOT);
    // The indexes registered for the statement learn of the change after its installs, each once (06-model.md).
    CN_TRY(store_set_open(txn, FMT_NAME_LABEL_SET, rel ? 0 : state->v[1], labels_set));
    val_ref old_v = {0};
    base_cursor cur = {stmt->old, stmt->old + stmt->old_len};
    const bool had_old = stmt->old_len != 0;
    if (had_old && stmt->old_lob) {
        // A large old value reaches the index as its LOB_REF, read through lob_read.
        const struct txn_env *env = txn_env(txn);
        lob_loc loc = {0};
        if (!fmt_lob_decode(&cur, &loc.lob) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
        loc = lob_loc_of(env->pool, env->sm, &loc.lob);
        static_assert(sizeof loc <= sizeof old_v.u.raw);
        old_v.tag = FMT_TAG_LOB_REF;
        memcpy(old_v.u.raw, &loc, sizeof loc);
    } else if (had_old && !val_decode(&cur, &old_v)) {
        return CN_ERR_CORRUPT_PAGE;
    }
    chg_keys.old_v = had_old ? &old_v : nullptr;
    CN_TRY(keys_change(txn, state, wait, &chg_keys, KEYS_SLOT));
    CN_TRY(userid_change(txn, state, wait, &chg_keys, STEP_SLOT));
    for (; state->v[3] < stmt->n; state->v[3]++) {
        struct store_stmt_index *ent = &stmt->entries[state->v[3]];
        CN_TRY(covers(txn, ent->index, owner, prop, labels_set, &covered));
        if (!covered) continue;
        CN_TRY(store_index_ops(ent->kind)->on_change(txn, ent->index, owner, prop, had_old ? &old_v : nullptr, value,
                                                     &ent->state, stmt->ctx, &ent->change, wait, &ent->prep));
        memset(&ent->change, 0, sizeof ent->change);
    }
    return value == nullptr || value->tag == FMT_TAG_NULL ? defer_presence(txn, owner) : CN_OK;
}

/* v[0] the name id, v[2] the model, v[3] its key's disambiguator, v[5] the stage: 0 the name's dictionary entries, 1
 * the descriptor and the instance row. */
cn_status store_graph_create(struct txn *sys, struct store_wstate *wst, struct sch_wait_desc *wait,
                             const struct base_src *name, uint64_t instance)
{
    if (instance == 0 || name->len > FMT_INLINE_VALUE_MAX - 8) return CN_ERR_ARGUMENT;
    struct wstate *state = (struct wstate *)wst->opaque;
    const struct store_name gname = {.kind = FMT_NAME_GRAPH, .body = *name};
    struct store_key names;
    uint32_t disamb = (uint32_t)state->v[3];
    bool found = false;
    uint64_t id = 0;
    if (!state->started) {
        CN_TRY(store_name_key(sys, &gname, false, &names, &disamb, &found, &id));
        if (found) return CN_ERR_ARGUMENT;
        CN_TRY(txn_seq_take(sys, FMT_SEQ_CATALOG, 0, 1, wait, &state->v[0]));
        if (state->v[0] >= FMT_PROP_USERID) return CN_ERR_CATALOG_FULL;
        state->v[3] = disamb;
        state->v[2] = STORE_MODEL_LPG;
        state->started = true;
    }
    if (state->v[6] == 0) {
        // "@id" is reserved with its fixed id when the database's first graph is created (06-model.md, user ids).
        static const cn_slice userid = {(const uint8_t *)"@id", 3};
        const struct store_name pname = {.kind = FMT_NAME_PROPERTY, .body = base_src_slice(&userid)};
        uint32_t pdisamb = (uint32_t)state->v[7];
        CN_TRY(store_name_key(sys, &pname, true, &names, &pdisamb, &found, &id));
        if (!found) CN_TRY(store_dict_put(sys, wst, wait, nullptr, nullptr, &pname, &names, FMT_PROP_USERID));
        state->done = state->appended = 0;
        state->v[6] = 1;
    }
    if (state->v[5] == 0) {
        // The name is written in this transaction itself: a system transaction cannot wait for another.
        CN_TRY(store_name_key(sys, &gname, true, &names, &disamb, &found, &id));
        CN_TRY(store_dict_put(sys, wst, wait, nullptr, nullptr, &gname, &names, state->v[0]));
        state->done = state->appended = 0;
        state->v[5] = 1;
    }
    const struct replace rep = {instance};
    return run(sys, state, wait, replace_step, &rep, 2);
}
