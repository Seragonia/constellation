/* Dictionary interning (07-mvcc.md): a statement queues its missing entries in a ticket and waits on it; one task
 * serves the queue, one system transaction at a time. */
#include <string.h>

#include "store_internal.h"

enum : uint8_t { TASK_IDLE, TASK_WRITE, TASK_COMMIT };
enum : uint32_t { RECORD_HEAD = 16, TASK_ENTRIES_PER_TURN = 32, TASK_SLABS = STORE_INTERN_SLABS };
static_assert(sizeof(struct store_intern) <= MEM_CHUNK_ALLOC_MAX);

static void ticket_free_locked(struct store_intern *srv, struct store_ticket *ticket)
{
    ticket->state = STORE_TICKET_FREE;
    ticket->cancelled = false;
    ticket->spilled = false;
    ticket->next = 0;
    ticket->bytes = 0;
    atomic_fetch_add_explicit(&srv->free_word, 1, memory_order_release);
}

static void ticket_free(struct store_intern *srv, struct store_ticket *ticket)
{
    os_mutex_lock(&srv->lock);
    ticket_free_locked(srv, ticket);
    os_mutex_unlock(&srv->lock);
    sch_wake(srv->sch, &srv->free_word);
}

static uint64_t rd_u64(const uint8_t *bytes)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val |= (uint64_t)bytes[i] << (8 * i);
    return val;
}

/* ---- the task ---- */

/* Bytes [off, off + n) of the ticket being served. */
static cn_status ticket_read(struct store_intern *srv, const struct store_ticket *ticket, uint64_t off, uint8_t *dst,
                             uint32_t n)
{
    if (!ticket->spilled) {
        if (off > ticket->bytes || n > ticket->bytes - off) return CN_ERR_CORRUPT_TEMP;
        memcpy(dst, ticket->inline_bytes + off, n);
        return CN_OK;
    }
    for (uint32_t got = 0, part = 0; got < n; got += part) {
        CN_TRY(tmp_stream_read_at(&srv->stream, off + got, dst + got, n - got, &part));
        if (part == 0) return CN_ERR_CORRUPT_TEMP;
    }
    return CN_OK;
}

/* The body of the record at base, a source the task alone reads. */
struct record {
    struct store_intern *srv;
    const struct store_ticket *ticket;
    uint64_t base;
};

static cn_status record_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct record *rec = src->ctx;
    *n = (uint32_t)(src->len - off < cap ? src->len - off : cap);
    return ticket_read(rec->srv, rec->ticket, rec->base + off, dst, *n);
}

/* A saved stream nobody read: its extents back to the temp space. */
static void ticket_drop_saved(struct store_intern *srv, struct store_ticket *ticket)
{
    srv->ctx.temp = ticket->temp;
    if (tmp_stream_load(&srv->ctx, ticket->saved, &srv->stream) == CN_OK) tmp_stream_drop(&srv->stream);
    ticket->spilled = false;
}

/* The system transaction ended with srv->result: every ticket of the batch learns it, a cancelled one is freed. */
static void publish(struct store_intern *srv)
{
    if (srv->loaded) {
        tmp_stream_drop(&srv->stream);
        srv->loaded = false;
        srv->tickets[srv->cur - 1].spilled = false;
    }
    bool freed = false;
    for (uint32_t idx = srv->batch; idx != 0;) {
        struct store_ticket *ticket = &srv->tickets[idx - 1];
        // Once done, the ticket is its statement's again, which may free and reuse it at once.
        idx = ticket->next;
        if (ticket->spilled) ticket_drop_saved(srv, ticket);
        os_mutex_lock(&srv->lock);
        const bool cancelled = ticket->cancelled;
        if (cancelled) {
            ticket_free_locked(srv, ticket);
        } else {
            ticket->status = srv->result;
            ticket->state = STORE_TICKET_DONE;
            atomic_fetch_add_explicit(&ticket->word, 1, memory_order_release);
        }
        os_mutex_unlock(&srv->lock);
        freed = freed || cancelled;
        if (!cancelled) sch_wake(srv->sch, &ticket->word);
    }
    if (freed) sch_wake(srv->sch, &srv->free_word);
    srv->batch = srv->cur = 0;
    srv->off = 0;
    srv->entry_started = false;
    srv->phase = TASK_IDLE;
}

static enum sch_turn_result task_fail(struct store_intern *srv, cn_status status)
{
    lob_write_abort(&srv->lob.writer);
    if (srv->sys != nullptr) {
        if (!srv->stmt_ended) (void)txn_stmt_end(srv->sys, status);
        txn_system_end(srv->sys);
        srv->sys = nullptr;
    }
    srv->result = status;
    publish(srv);
    return SCH_AGAIN;
}

/* Begins a system transaction when a ticket is queued and takes every queued ticket into it. */
static enum sch_turn_result task_idle(struct store *store, struct sch_wait_desc *wait, cn_status *result)
{
    struct store_intern *srv = store->intern;
    os_mutex_lock(&srv->lock);
    const bool stop = srv->stop, queued = srv->head != 0;
    const uint32_t word = atomic_load_explicit(&srv->word, memory_order_acquire);
    os_mutex_unlock(&srv->lock);
    if (!queued) {
        if (stop) {
            *result = CN_OK;
            return SCH_DONE;
        }
        sch_wait_arm(wait, &srv->word, word);
        return SCH_WAIT;
    }
    struct txn *sys = nullptr;
    cn_status status = txn_system_begin(store->mgr, &sys);
    // Only ckpt's own system transaction, at database creation, holds it, and only briefly.
    if (status == CN_ERR_BUSY) return SCH_AGAIN;
    uint32_t stmt_no = 0;
    if (status == CN_OK) {
        status = txn_stmt_begin(sys, true, &stmt_no);
        if (status != CN_OK) txn_system_end(sys);
    }
    os_mutex_lock(&srv->lock);
    srv->batch = srv->head;
    srv->head = srv->tail = 0;
    for (uint32_t idx = srv->batch; idx != 0; idx = srv->tickets[idx - 1].next)
        srv->tickets[idx - 1].state = STORE_TICKET_SERVING;
    os_mutex_unlock(&srv->lock);
    srv->cur = srv->batch;
    srv->off = 0;
    srv->entry_started = srv->stmt_ended = false;
    if (status != CN_OK) return task_fail(srv, status);
    srv->sys = sys;
    srv->phase = TASK_WRITE;
    return SCH_AGAIN;
}

/* A term record of a KS_TERM2ID or KS_FT_TERM ticket, written like a name: its key component's first bytes, the
 * component's hash when it is cut, then the term's encoding. */
static cn_status term_write(struct store_intern *srv, const struct store_ticket *ticket, uint64_t comp_len,
                            uint64_t len, struct sch_wait_desc *wait)
{
    const uint32_t head = comp_len < FMT_KEY_CUT_PREFIX ? (uint32_t)comp_len : FMT_KEY_CUT_PREFIX;
    const uint32_t hashed = comp_len > FMT_KEY_CUT_PREFIX ? FMT_KEY_HASH_BYTES : 0;
    if (comp_len == 0 || len <= (uint64_t)head + hashed) return CN_ERR_CORRUPT_TEMP;
    struct store_scan scan = {.len = comp_len};
    uint8_t hash[FMT_KEY_HASH_BYTES] = {0};
    const uint64_t base = srv->off + RECORD_HEAD;
    CN_TRY(ticket_read(srv, ticket, base, scan.head, head));
    if (hashed != 0) CN_TRY(ticket_read(srv, ticket, base + head, hash, hashed));
    struct record body = {srv, ticket, base + head + hashed};
    const struct base_src enc = {len - head - hashed, record_read, &body};
    const struct store_dict dict = {ticket->graph, ticket->index, ticket->keyspace};
    struct store_key key;
    bool found = false;
    uint64_t got = 0;
    if (!srv->entry_started) {
        uint32_t disamb = 0;
        CN_TRY(store_term_lookup(srv->sys, &dict, &scan, hash, &enc, false, &key, &disamb, &found, &got));
        if (!found) {
            const uint16_t seq = ticket->keyspace == FMT_KS_TERM2ID ? FMT_SEQ_TERM : FMT_SEQ_FT_TERM;
            CN_TRY(txn_seq_take(srv->sys, seq, ticket->graph, 1, wait, &srv->id));
            srv->disamb = disamb;
            srv->entry_started = true;
            memset(&srv->ws, 0, sizeof srv->ws);
            memset(&srv->lob, 0, sizeof srv->lob);
        }
    }
    if (srv->entry_started) {
        uint32_t disamb = srv->disamb;
        CN_TRY(store_term_lookup(srv->sys, &dict, &scan, hash, &enc, true, &key, &disamb, &found, &got));
        CN_TRY(store_term_put(srv->sys, &srv->ws, wait, &srv->ctx, &srv->lob, &dict, &key, srv->id, &enc));
        srv->entry_started = false;
    }
    srv->off += RECORD_HEAD + len;
    return CN_OK;
}

/* The entry at srv->off: looked up again, then written with an id taken now, so ids follow submission order. */
static cn_status entry_write(struct store_intern *srv, const struct store_ticket *ticket, struct sch_wait_desc *wait)
{
    uint8_t rec[RECORD_HEAD];
    CN_TRY(ticket_read(srv, ticket, srv->off, rec, RECORD_HEAD));
    const uint64_t len = rd_u64(rec + 8);
    if (ticket->keyspace != FMT_KS_NAMES) return term_write(srv, ticket, rd_u64(rec), len, wait);
    struct record body = {srv, ticket, srv->off + RECORD_HEAD};
    const struct store_name name = {.kind = ticket->kind, .count = rd_u64(rec), .body = {len, record_read, &body}};
    struct store_key key;
    bool found = false;
    uint64_t got = 0;
    if (!srv->entry_started) {
        uint32_t disamb = 0;
        CN_TRY(store_name_key(srv->sys, &name, false, &key, &disamb, &found, &got));
        if (!found) {
            const uint16_t seq = store_name_is_set(ticket->kind) ? FMT_SEQ_SET : FMT_SEQ_CATALOG;
            CN_TRY(txn_seq_take(srv->sys, seq, 0, 1, wait, &srv->id));
            // The last catalog id is @id's, reserved at creation.
            if (seq == FMT_SEQ_CATALOG && srv->id >= FMT_PROP_USERID) return CN_ERR_CATALOG_FULL;
            srv->disamb = disamb;
            srv->entry_started = true;
            memset(&srv->ws, 0, sizeof srv->ws);
            memset(&srv->lob, 0, sizeof srv->lob);
        }
    }
    if (srv->entry_started) {
        // An entry whose id is taken is half written: its key is rebuilt, never looked up again.
        uint32_t disamb = srv->disamb;
        CN_TRY(store_name_key(srv->sys, &name, true, &key, &disamb, &found, &got));
        CN_TRY(store_dict_put(srv->sys, &srv->ws, wait, &srv->ctx, &srv->lob, &name, &key, srv->id));
        srv->entry_started = false;
    }
    srv->off += RECORD_HEAD + len;
    return CN_OK;
}

static enum sch_turn_result task_write(struct store_intern *srv, struct sch_wait_desc *wait)
{
    for (uint32_t entries = 0; srv->cur != 0;) {
        struct store_ticket *ticket = &srv->tickets[srv->cur - 1];
        if (srv->off == 0 && !srv->entry_started) {
            os_mutex_lock(&srv->lock);
            const bool cancelled = ticket->cancelled;
            os_mutex_unlock(&srv->lock);
            // Nobody waits for a cancelled ticket's entries.
            if (cancelled) srv->off = ticket->bytes;
        }
        if (srv->off == ticket->bytes) {
            if (srv->loaded) {
                tmp_stream_drop(&srv->stream);
                srv->loaded = false;
                ticket->spilled = false;
            }
            srv->cur = ticket->next;
            srv->off = 0;
            continue;
        }
        if (ticket->spilled && !srv->loaded) {
            srv->ctx.temp = ticket->temp;
            const cn_status status = tmp_stream_load(&srv->ctx, ticket->saved, &srv->stream);
            if (status != CN_OK) return task_fail(srv, status);
            srv->loaded = true;
        }
        if (entries++ == TASK_ENTRIES_PER_TURN) return SCH_AGAIN;
        const cn_status status = entry_write(srv, ticket, wait);
        if (status == CN_WAIT) return SCH_WAIT;
        if (status != CN_OK) return task_fail(srv, status);
    }
    srv->phase = TASK_COMMIT;
    return SCH_AGAIN;
}

static enum sch_turn_result task_commit(struct store_intern *srv, struct sch_wait_desc *wait)
{
    const struct txn_env *env = txn_env(srv->sys);
    // A commit that waited is called again alone: the statement already ended.
    if (!srv->stmt_ended) {
        srv->stmt_ended = true;
        const cn_status status = txn_stmt_end(srv->sys, CN_OK);
        if (status != CN_OK) return task_fail(srv, status);
    }
    const cn_status status = env->commit(env->ckpt, srv->sys, wait);
    if (status == CN_WAIT) return SCH_WAIT;
    txn_system_end(srv->sys);
    srv->sys = nullptr;
    srv->result = status;
    publish(srv);
    return SCH_AGAIN;
}

static enum sch_turn_result intern_turn(void *arg, struct sch_wait_desc *wait, cn_status *result)
{
    struct store *store = arg;
    struct store_intern *srv = store->intern;
    if (srv->phase == TASK_IDLE) return task_idle(store, wait, result);
    if (srv->phase == TASK_WRITE) return task_write(srv, wait);
    return task_commit(srv, wait);
}

cn_status store_intern_open(struct store *store)
{
    struct store_intern *srv = nullptr;
    CN_TRY(mem_chunk_alloc(&store->chunk, sizeof *srv, 64, (void **)&srv));
    memset(srv, 0, sizeof *srv);
    const struct txn_env *env = txn_mgr_env(store->mgr);
    srv->sch = env->sch;
    CN_TRY(buf_account_open(env->pool, TASK_SLABS, TASK_SLABS, &srv->account));
    srv->ctx =
        (struct run_ctx){.runtime = store->runtime, .account = srv->account, .pool = env->pool, .error = &srv->error};
    os_mutex_init(&srv->lock, OS_RANK_TXN_TABLES);
    store->intern = srv;
    return CN_OK;
}

cn_status store_start(struct store *store)
{
    struct store_intern *srv = store->intern;
    if (srv->owner != nullptr) return CN_ERR_MISUSE;
    cn_status status = sch_owner_open(srv->sch, SCH_TICKETS_DEFAULT, nullptr, &srv->owner);
    if (status == CN_OK) {
        status = sch_task_spawn(srv->sch, srv->owner, SCH_CLASS_BACKGROUND_JOB, intern_turn, store, &srv->task);
        if (status == CN_OK) {
            // Statements wait for it, so it runs ahead of them.
            sch_task_set_urgent(srv->sch, srv->task, true);
            return CN_OK;
        }
        sch_owner_close(srv->sch, srv->owner);
        srv->owner = nullptr;
    }
    return status;
}

void store_intern_close(struct store *store)
{
    struct store_intern *srv = store->intern;
    // Only a started store has a task, and only the host thread that started it parks for its end.
    if (srv->owner != nullptr) {
        os_mutex_lock(&srv->lock);
        srv->stop = true;
        os_mutex_unlock(&srv->lock);
        atomic_fetch_add_explicit(&srv->word, 1, memory_order_release);
        sch_wake(srv->sch, &srv->word);
        sch_owner_close(srv->sch, srv->owner);
    }
    os_mutex_deinit(&srv->lock);
    mem_account_close(store->runtime, srv->account);
}

void store_intern_cancel(struct store *store, uint32_t ticket)
{
    struct store_intern *srv = store->intern;
    struct store_ticket *tkt = &srv->tickets[ticket - 1];
    os_mutex_lock(&srv->lock);
    const bool owned = tkt->state == STORE_TICKET_QUEUED || tkt->state == STORE_TICKET_SERVING;
    if (owned)
        tkt->cancelled = true;
    else
        ticket_free_locked(srv, tkt);
    os_mutex_unlock(&srv->lock);
    if (!owned) sch_wake(srv->sch, &srv->free_word);
}

/* ---- the statement's side ---- */

/* An entry as a dictionary name, with what its body source reads. */
struct lob_body {
    buf_pool *pool;
    struct sm *sm;
    lob_loc loc;
    uint64_t skip;
};
struct entry {
    struct store_name name;
    cn_slice bytes;
    struct lob_body lob;
    val_ref term; /* a term dictionary's entry */
};
typedef cn_status entry_fn(const void *ctx, uint64_t idx, struct entry *out);
typedef cn_status id_fn(void *ctx, uint64_t idx, uint64_t id);

static cn_status lob_body_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct lob_body *body = src->ctx;
    const uint32_t want = (uint32_t)(src->len - off < cap ? src->len - off : cap);
    for (*n = 0; *n < want;) {
        uint32_t part = 0;
        CN_TRY(lob_read(body->pool, body->sm, &body->loc, body->skip + off + *n, dst + *n, want - *n, &part));
        if (part == 0) return CN_ERR_CORRUPT_PAGE;
        *n += part;
    }
    return CN_OK;
}

/* A string for a name kind, a list of ascending ids for a set kind; either may be a large value. */
static cn_status entry_of(const struct txn_env *env, uint8_t kind, const val_ref *val, struct entry *out)
{
    const uint8_t tag = store_name_is_set(kind) ? FMT_TAG_LIST : FMT_TAG_STRING;
    out->name = (struct store_name){.kind = kind};
    if (val->tag == FMT_TAG_LOB_REF) {
        struct lob_body *body = &out->lob;
        *body = (struct lob_body){.pool = env->pool, .sm = env->sm};
        memcpy(&body->loc, val->u.raw, sizeof body->loc);
        if (body->loc.lob.inner_tag != tag) return CN_ERR_TYPE;
        uint8_t head[STORE_NAME_HEAD] = {tag};
        uint32_t got = 0;
        CN_TRY(lob_read(env->pool, env->sm, &body->loc, 0, head + 1, sizeof head - 1, &got));
        base_cursor cur = {head, head + 1 + got};
        struct fmt_value_head vhead;
        if (!fmt_value_head_decode(&cur, &vhead)) return CN_ERR_ARGUMENT;
        body->skip = (uint64_t)(cur.p - head) - 1;
        // A string's head holds its length as the count; a name keeps a count only for a set.
        const bool set = tag == FMT_TAG_LIST;
        const uint64_t body_len = set ? vhead.byte_len : vhead.count;
        if (body->skip + body_len != body->loc.lob.len) return CN_ERR_ARGUMENT;
        out->name.count = set ? vhead.count : 0;
        out->name.body = (struct base_src){body_len, lob_body_read, body};
        return CN_OK;
    }
    if (val->tag != tag) return CN_ERR_TYPE;
    out->bytes = val->u.s;
    if (tag == FMT_TAG_LIST) {
        base_cursor cur = {val->u.s.ptr, val->u.s.ptr + val->u.s.len};
        uint64_t bytes = 0;
        if (!base_rd_leb128(&cur, &out->name.count) || !base_rd_leb128(&cur, &bytes) ||
            bytes != (uint64_t)(cur.end - cur.p))
            return CN_ERR_ARGUMENT;
        out->bytes = (cn_slice){cur.p, (uint32_t)bytes};
    }
    out->name.body = base_src_slice(&out->bytes);
    return CN_OK;
}

/* The ticket a statement fills, and the temp stream its records spill to past the inline bytes. */
struct fill {
    struct store_ticket *ticket;
    struct run_ctx ctx;
    struct tmp_stream stream;
    bool spilled;
};

static cn_status fill_put(struct fill *fill, const uint8_t *bytes, uint32_t n)
{
    struct store_ticket *ticket = fill->ticket;
    if (!fill->spilled) {
        if (ticket->bytes + n <= STORE_TICKET_INLINE) {
            memcpy(ticket->inline_bytes + ticket->bytes, bytes, n);
            ticket->bytes += n;
            return CN_OK;
        }
        CN_TRY(tmp_stream_create(&fill->ctx, TMP_REWINDABLE, &fill->stream));
        fill->spilled = true;
        if (ticket->bytes != 0)
            CN_TRY(tmp_stream_append(&fill->stream, (cn_slice){ticket->inline_bytes, (uint32_t)ticket->bytes}));
    }
    CN_TRY(tmp_stream_append(&fill->stream, (cn_slice){bytes, n}));
    ticket->bytes += n;
    return CN_OK;
}

static void put_u64(uint8_t *bytes, uint64_t val)
{
    for (uint32_t i = 0; i < 8; i++) bytes[i] = (uint8_t)(val >> (8 * i));
}

/* A term's record: its component's length, the body's length, then the body term_write reads. */
static cn_status fill_term(struct fill *fill, const struct store_term *term)
{
    const struct store_scan *scan = &term->scan;
    const uint32_t head = scan->len < FMT_KEY_CUT_PREFIX ? (uint32_t)scan->len : FMT_KEY_CUT_PREFIX;
    const uint32_t hashed = scan->len > FMT_KEY_CUT_PREFIX ? FMT_KEY_HASH_BYTES : 0;
    const struct base_src *enc = &term->enc.src;
    uint8_t rec[RECORD_HEAD];
    put_u64(rec, scan->len);
    put_u64(rec + 8, head + hashed + enc->len);
    CN_TRY(fill_put(fill, rec, RECORD_HEAD));
    CN_TRY(fill_put(fill, scan->head, head));
    if (hashed != 0) CN_TRY(fill_put(fill, term->hash, hashed));
    uint8_t chunk[1024];
    for (uint64_t off = 0; off < enc->len;) {
        const uint32_t n = (uint32_t)(enc->len - off < sizeof chunk ? enc->len - off : sizeof chunk);
        CN_TRY(store_src_read(enc, off, chunk, n));
        CN_TRY(fill_put(fill, chunk, n));
        off += n;
    }
    return CN_OK;
}

static cn_status fill_entry(struct fill *fill, const struct store_name *name)
{
    uint8_t chunk[1024];
    put_u64(chunk, name->count);
    put_u64(chunk + 8, name->body.len);
    CN_TRY(fill_put(fill, chunk, RECORD_HEAD));
    for (uint64_t off = 0; off < name->body.len;) {
        const uint32_t n = (uint32_t)(name->body.len - off < sizeof chunk ? name->body.len - off : sizeof chunk);
        CN_TRY(store_src_read(&name->body, off, chunk, n));
        CN_TRY(fill_put(fill, chunk, n));
        off += n;
    }
    return CN_OK;
}

/* A free ticket for stmt, or CN_WAIT until one is freed. */
static cn_status fill_take(struct store_intern *srv, struct store_stmt *stmt, uint8_t kind,
                           const struct store_dict *dict, struct fill *fill, struct sch_wait_desc *wait)
{
    const uint32_t word = atomic_load_explicit(&srv->free_word, memory_order_acquire);
    os_mutex_lock(&srv->lock);
    uint32_t idx = 0;
    while (idx < STORE_TICKETS && srv->tickets[idx].state != STORE_TICKET_FREE) idx++;
    if (idx < STORE_TICKETS) {
        struct store_ticket *ticket = &srv->tickets[idx];
        ticket->state = STORE_TICKET_FILLING;
        ticket->kind = kind;
        ticket->keyspace = dict != nullptr ? dict->keyspace : FMT_KS_NAMES;
        ticket->graph = dict != nullptr ? dict->graph : 0;
        ticket->index = dict != nullptr ? dict->index : 0;
    }
    os_mutex_unlock(&srv->lock);
    if (idx == STORE_TICKETS) {
        sch_wait_arm(wait, &srv->free_word, word);
        return CN_WAIT;
    }
    *fill = (struct fill){.ticket = &srv->tickets[idx], .ctx = *stmt->ctx};
    stmt->ticket = idx + 1;
    return CN_OK;
}

static void fill_abandon(struct store_intern *srv, struct store_stmt *stmt, struct fill *fill)
{
    if (fill->spilled) tmp_stream_drop(&fill->stream);
    if (fill->ticket == nullptr) return;
    ticket_free(srv, fill->ticket);
    stmt->ticket = 0;
}

/* Hands the filled ticket to the task. */
static cn_status fill_queue(struct store_intern *srv, struct fill *fill, struct sch_wait_desc *wait)
{
    struct store_ticket *ticket = fill->ticket;
    if (fill->spilled) {
        CN_TRY(tmp_stream_seal(&fill->stream));
        tmp_stream_save(&fill->stream, ticket->saved);
        ticket->temp = fill->ctx.temp;
        ticket->spilled = true;
        fill->spilled = false;
    }
    const uint32_t word = atomic_load_explicit(&ticket->word, memory_order_acquire);
    const uint32_t idx = (uint32_t)(ticket - srv->tickets) + 1;
    os_mutex_lock(&srv->lock);
    ticket->state = STORE_TICKET_QUEUED;
    if (srv->tail != 0)
        srv->tickets[srv->tail - 1].next = idx;
    else
        srv->head = idx;
    srv->tail = idx;
    os_mutex_unlock(&srv->lock);
    atomic_fetch_add_explicit(&srv->word, 1, memory_order_release);
    sch_wake(srv->sch, &srv->word);
    sch_wait_arm(wait, &ticket->word, word);
    return CN_OK;
}

/* v the ticket, index + 1, and the phase. */
struct intern_state {
    uint32_t ticket;
    uint8_t phase;
};
static_assert(sizeof(struct intern_state) <= STORE_WSTATE_BYTES);
enum : uint8_t { INTERN_LOOKUP = 0, INTERN_WAIT = 1, INTERN_CHECK = 2 };

/* Every entry is looked up; the missing ones go to one ticket, and the call that queues it returns CN_WAIT. The
 * re-call after the ticket is done looks them up again, and finds them all. */
static cn_status intern(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint8_t kind,
                        const struct store_dict *dict, uint64_t n, entry_fn *entry, const void *entry_ctx, id_fn *id,
                        void *id_ctx)
{
    struct store_intern *srv = ((struct store *)txn_env(txn)->store)->intern;
    struct store_stmt *stmt = *txn_stmt_state(txn);
    struct intern_state *state = (struct intern_state *)wst->opaque;
    if (stmt == nullptr) return CN_ERR_ARGUMENT;
    if (state->phase == INTERN_WAIT) {
        struct store_ticket *ticket = &srv->tickets[state->ticket - 1];
        const uint32_t word = atomic_load_explicit(&ticket->word, memory_order_acquire);
        os_mutex_lock(&srv->lock);
        const bool done = ticket->state == STORE_TICKET_DONE;
        const cn_status result = ticket->status;
        os_mutex_unlock(&srv->lock);
        if (!done) {
            sch_wait_arm(wait, &ticket->word, word);
            return CN_WAIT;
        }
        ticket_free(srv, ticket);
        stmt->ticket = 0;
        memset(state, 0, sizeof *state);
        CN_TRY(result);
        state->phase = INTERN_CHECK;
    }
    struct fill fill = {0};
    struct store_term term;
    cn_status status = CN_OK;
    for (uint64_t idx = 0; idx < n && status == CN_OK; idx++) {
        struct entry ent;
        struct store_key key;
        uint32_t disamb = 0;
        bool found = false;
        uint64_t got = 0;
        status = entry(entry_ctx, idx, &ent);
        if (status == CN_OK && dict != nullptr)
            status = store_term_key(txn, dict, &ent.term, false, &key, &disamb, &found, &got, &term);
        else if (status == CN_OK)
            status = store_name_key(txn, &ent.name, false, &key, &disamb, &found, &got);
        if (status != CN_OK) break;
        if (found) {
            status = id(id_ctx, idx, got);
        } else if (state->phase == INTERN_CHECK) {
            // The system transaction committed every entry, so one still missing is a broken dictionary.
            status = CN_ERR_INTERNAL;
        } else {
            if (srv->owner == nullptr)
                // Nothing would serve the ticket on a store that was never started.
                status = CN_ERR_MISUSE;
            else if (fill.ticket == nullptr)
                status = fill_take(srv, stmt, kind, dict, &fill, wait);
            if (status == CN_OK) status = dict != nullptr ? fill_term(&fill, &term) : fill_entry(&fill, &ent.name);
        }
    }
    if (status == CN_OK && fill.ticket != nullptr) status = fill_queue(srv, &fill, wait);
    if (status != CN_OK) {
        // An entry source that waited is read again from the start on the re-call.
        fill_abandon(srv, stmt, &fill);
        if (status != CN_WAIT) memset(state, 0, sizeof *state);
        return status;
    }
    if (fill.ticket == nullptr) {
        memset(state, 0, sizeof *state);
        return CN_OK;
    }
    state->ticket = stmt->ticket;
    state->phase = INTERN_WAIT;
    return CN_WAIT;
}

struct val_entries {
    cn_status (*entry)(void *ctx, uint64_t idx, val_ref *val);
    void *ctx;
    const struct txn_env *env;
    const struct store_dict *dict;
    uint8_t kind;
};

static cn_status val_entry(const void *ctx, uint64_t idx, struct entry *out)
{
    const struct val_entries *ves = ctx;
    val_ref val;
    CN_TRY(ves->entry(ves->ctx, idx, &val));
    if (ves->dict == nullptr) return entry_of(ves->env, ves->kind, &val, out);
    // A full-text term is a string; an RDF term is any term value.
    if (ves->dict->keyspace == FMT_KS_FT_TERM && store_value_tag(&val) != FMT_TAG_STRING) return CN_ERR_TYPE;
    out->term = val;
    return CN_OK;
}

cn_status store_intern_each(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                            uint16_t dict_keyspace, uint8_t kind, uint64_t graph, uint64_t index, uint64_t n,
                            cn_status (*entry)(void *ctx, uint64_t idx, val_ref *val),
                            cn_status (*id)(void *ctx, uint64_t idx, uint64_t id), void *ctx)
{
    if (dict_keyspace == FMT_KS_TERM2ID || dict_keyspace == FMT_KS_FT_TERM) {
        if (kind != 0 || (dict_keyspace == FMT_KS_TERM2ID && index != 0)) return CN_ERR_ARGUMENT;
        const struct store_dict dict = {graph, index, dict_keyspace};
        struct val_entries ves = {entry, ctx, txn_env(txn), &dict, 0};
        return intern(txn, wst, wait, 0, &dict, n, val_entry, &ves, id, ctx);
    }
    if (dict_keyspace != FMT_KS_NAMES) return CN_ERR_ARGUMENT;
    if (kind < FMT_NAME_LABEL || kind > FMT_NAME_SCHEMA || store_name_is_set(kind) || graph != 0 || index != 0)
        return CN_ERR_ARGUMENT;
    struct val_entries ves = {entry, ctx, txn_env(txn), nullptr, kind};
    return intern(txn, wst, wait, kind, nullptr, n, val_entry, &ves, id, ctx);
}

struct intern_array {
    const val_ref *entries;
    uint64_t *ids;
};

// The callback type is shared with array_id, which writes through ctx.
// cppcheck-suppress constParameterCallback
static cn_status array_entry(void *ctx, uint64_t idx, val_ref *val)
{
    *val = ((const struct intern_array *)ctx)->entries[idx];
    return CN_OK;
}

static cn_status array_id(void *ctx, uint64_t idx, uint64_t id)
{
    ((struct intern_array *)ctx)->ids[idx] = id;
    return CN_OK;
}

cn_status store_intern_n(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint16_t dict_keyspace,
                         uint8_t kind, uint64_t graph, uint64_t index, const val_ref *entries, uint32_t n,
                         uint64_t *ids)
{
    struct intern_array arr = {entries, ids};
    return store_intern_each(txn, wst, wait, dict_keyspace, kind, graph, index, n, array_entry, array_id, &arr);
}

static cn_status one_id(void *ctx, uint64_t, uint64_t id)
{
    *(uint64_t *)ctx = id;
    return CN_OK;
}

/* A set's ids as its list body, 9 bytes per id, made as they are read. */
struct id_list {
    store_id_fn *id_at;
    void *ctx;
};

static cn_status ids_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct id_list *list = src->ctx;
    *n = (uint32_t)(src->len - off < cap ? src->len - off : cap);
    for (uint32_t i = 0; i < *n;) {
        const uint64_t pos = off + i;
        uint64_t id = 0;
        CN_TRY(list->id_at(list->ctx, pos / 9, &id));
        for (uint32_t byte = (uint32_t)(pos % 9); byte < 9 && i < *n; byte++, i++)
            dst[i] = byte == 0 ? FMT_TAG_INTEGER : (uint8_t)(id >> (8 * (byte - 1)));
    }
    return CN_OK;
}

static cn_status ids_at(void *ctx, uint64_t idx, uint64_t *id)
{
    *id = ((const uint64_t *)ctx)[idx];
    return CN_OK;
}

/* One prepared name. */
static cn_status name_entry(const void *ctx, uint64_t, struct entry *out)
{
    out->name = *(const struct store_name *)ctx;
    return CN_OK;
}

cn_status store_intern_set(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint8_t kind,
                           const uint64_t *ids, uint32_t n, uint64_t *set_id)
{
    return store_intern_set_each(txn, wst, wait, kind, n, ids_at, (void *)(uintptr_t)ids, set_id);
}

cn_status store_intern_set_each(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait, uint8_t kind,
                                uint64_t n, store_id_fn *id_at, void *ctx, uint64_t *set_id)
{
    if (!store_name_is_set(kind)) return CN_ERR_ARGUMENT;
    uint64_t last = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t id = 0;
        CN_TRY(id_at(ctx, i, &id));
        if (id > INT64_MAX || (i > 0 && id <= last)) return CN_ERR_ARGUMENT;
        last = id;
    }
    struct id_list list = {id_at, ctx};
    const struct store_name name = {.kind = kind, .count = n, .body = {n * 9, ids_read, &list}};
    return intern(txn, wst, wait, kind, nullptr, 1, name_entry, &name, one_id, set_id);
}

cn_status store_intern_name(struct txn *txn, struct store_wstate *wst, struct sch_wait_desc *wait,
                            const struct store_name *name, uint64_t *id)
{
    return intern(txn, wst, wait, name->kind, nullptr, 1, name_entry, name, one_id, id);
}
