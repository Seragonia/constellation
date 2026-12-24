/* Recorded histories of concurrent transactions: a snapshot every read agrees with, no write over a version newer than
 * it, and among serializable transactions no cycle of dependencies. */
#include "oracle.h"

enum : uint32_t {
    TXNS_MAX = 64, /* one bit each in a word of edges */
    OPS_MAX = 32,
    OPS_RANDOM = 5, /* most of a random transaction */
    ELEMS_MAX = 512,
    SEEN_MAX = 1u << 18, /* in one part per session and one for the last reader */
    SESSIONS_MAX = 4,
    LISTS = 4,
    HUBS = 6,
    GROUPS = 6,
};
enum : int32_t { DELETED = -1, ANY_HUB = -1 };

/* OP_LIST, OP_APPEND: a node's list. OP_MATCH: nodes of some groups, relationships of some groups or of a hub. OP_LAST:
 * the element written last, by an ordered read that ends after one row. */
enum op_kind : uint8_t { OP_LIST, OP_APPEND, OP_MATCH, OP_COUNT, OP_LAST, OP_INSERT, OP_SET, OP_DELETE };
enum level : uint8_t { LEVEL_SNAPSHOT, LEVEL_SERIALIZABLE, LEVEL_READ_ONLY };

struct op {
    enum op_kind kind;
    bool rel;               /* relationships in place of nodes */
    bool hit;               /* a write that found its element */
    uint32_t key, elem;     /* key: a list's node; of a hub's relationships, 1 when read from their end;
                             * of a range, 1 when read by one equality per value */
    int32_t hub, low, high; /* OP_MATCH: groups low up to high of hub's relationships, or of all */
    int32_t group, shift;   /* OP_SET adds shift to the group it finds */
    uint32_t stamp;         /* of the version written */
    uint32_t seen_at, n_seen;
};

struct seen {
    uint32_t elem, stamp;
    int32_t group;
};

struct txn_record {
    struct op ops[OPS_MAX];
    uint32_t n_ops;
    enum level level;
    bool committed, writes;
    uint64_t csn, snapshot;
    uint32_t begin_from, begin_to, end_from, end_to; /* the history's clock around the begin and the commit */
};

/* An element's group and the number of its last write; DELETED: absent. */
struct state {
    int32_t group;
    uint32_t stamp;
};

struct version {
    uint64_t csn;
    uint32_t txn, elem;
    struct state state;
};

struct elem {
    struct version versions[TXNS_MAX];
    uint32_t n;
    int32_t hub;
    bool rel;
    _Atomic uint32_t ready;
};

struct history {
    struct txn_record txns[TXNS_MAX];
    struct elem elems[ELEMS_MAX];
    struct version appends[LISTS][TXNS_MAX * 8];
    uint32_t n_appends[LISTS];
    struct seen seen[SEEN_MAX];
    uint32_t order[TXNS_MAX], n_order; /* the committed writers by commit number */
    _Atomic uint32_t n_txns, n_elems, n_stamps, clock;
};
static struct history history;

struct session {
    cn_conn conn;
    struct rng rng;
    struct txn_record *txn; /* the open one */
    uint32_t ops_left;
    enum level level; /* of the read-write transactions it begins */
    uint32_t txns_left;
    uint32_t seen_at, seen_end;
    bool broken;
};

static uint32_t tick(void)
{
    return atomic_fetch_add_explicit(&history.clock, 1, memory_order_seq_cst);
}

/* ---- statements ---- */

struct ask {
    const char *text;
    int64_t values[3]; /* $a, $b, $c */
};

static cn_status seen_add(struct session *session, struct op *op, struct seen seen)
{
    if (session->seen_at == session->seen_end) return CN_ERR_LIMIT_TOO_SMALL;
    history.seen[session->seen_at++] = seen;
    op->n_seen++;
    return CN_OK;
}

static cn_status seen_list(struct session *session, struct op *op, const cn_value *list)
{
    if (list->type != CN_TYPE_STRING || (list->flags & CN_VALUE_LARGE) != 0) return CN_ERR_TYPE;
    uint32_t elem = 0;
    for (uint64_t i = 0; i < list->u.bytes.len; i++) {
        const uint8_t byte = list->u.bytes.ptr[i];
        if (byte != ',') {
            elem = elem * 10 + (uint32_t)(byte - '0');
            continue;
        }
        CN_TRY(seen_add(session, op, (struct seen){.elem = elem}));
        elem = 0;
    }
    return CN_OK;
}

/* Rows of an element, its stamp and its group, or one row of a list. */
static cn_status ask_rows(struct session *session, cn_batch batch, struct op *op)
{
    uint32_t rows = 0;
    CN_TRY(cn_batch_rows(batch, &rows));
    for (uint32_t row = 0; row < rows; row++) {
        op->hit = true;
        cn_value cells[3] = {0};
        const bool list = op->kind == OP_LIST || op->kind == OP_APPEND;
        const uint32_t columns = list || op->kind == OP_COUNT ? 1 : 3;
        for (uint32_t i = 0; i < columns; i++) CN_TRY(cn_batch_value(batch, i, row, &cells[i]));
        if (list) {
            CN_TRY(seen_list(session, op, &cells[0]));
            continue;
        }
        for (uint32_t i = 0; i < columns; i++)
            if (cells[i].type != CN_TYPE_INT64) return CN_ERR_TYPE;
        const struct seen seen = {(uint32_t)cells[0].u.i64, (uint32_t)cells[1].u.i64, (int32_t)cells[2].u.i64};
        CN_TRY(seen_add(session, op, seen));
    }
    return CN_OK;
}

static cn_status ask_run(struct session *session, const struct ask *ask, struct op *op, cn_error *error)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    CN_TRY(cn_prepare(session->conn, CN_LANG_OPENCYPHER, ask->text, strlen(ask->text), 0, &stmt, error));
    static const char *const names[] = {"$a", "$b", "$c"};
    cn_status status = CN_OK;
    for (uint32_t i = 0; status == CN_OK && i < 3; i++) {
        const cn_value value = {.type = CN_TYPE_INT64, .u.i64 = ask->values[i]};
        if (strstr(ask->text, names[i]) != nullptr) status = cn_bind_value(stmt, names[i] + 1, 1, &value);
    }
    if (status == CN_OK) status = cn_execute(stmt, &result, error);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, error)) == CN_OK) {
            status = ask_rows(session, batch, op);
            cn_batch_release(batch);
            if (status != CN_OK) break;
        }
        if (status == CN_EOF) status = CN_OK;
        const cn_status closed = cn_result_close(result);
        if (status == CN_OK) status = closed;
    }
    const cn_status closed = cn_stmt_close(stmt);
    return status == CN_OK ? closed : status;
}

/* The insert of a new element, absent until it commits. */
static struct op op_insert(bool rel, int32_t hub, int32_t group)
{
    static_assert(TXNS_MAX * OPS_RANDOM + OPS_MAX <= ELEMS_MAX);
    const uint32_t id = atomic_fetch_add_explicit(&history.n_elems, 1, memory_order_relaxed);
    struct elem *elem = &history.elems[id];
    elem->rel = rel;
    elem->hub = hub;
    atomic_store_explicit(&elem->ready, 1, memory_order_release);
    return (struct op){.kind = OP_INSERT, .rel = rel, .hub = hub, .elem = id, .group = group};
}

/* The statement of op. A range of one group is written as an equality. */
static struct ask op_ask(const struct op *op)
{
    const bool one = op->high == op->low + 1;
    switch (op->kind) {
    case OP_LIST: return (struct ask){"MATCH (n:K {k: $a}) RETURN n.l", {op->key}};
    case OP_APPEND:
        return (struct ask){"MATCH (n:K {k: $a}) SET n.l = n.l + toString($b) + ',' RETURN n.l", {op->key, op->elem}};
    case OP_COUNT:
        return (struct ask){op->rel ? "MATCH ()-[e:R]->() RETURN count(e)" : "MATCH (e:E) RETURN count(e)", {0}};
    case OP_LAST:
        return (struct ask){op->rel ? "MATCH ()-[e:R]->() WHERE e.s > 0 RETURN e.v, e.s, e.g ORDER BY e.s DESC LIMIT 1"
                                    : "MATCH (e:E) WHERE e.s > 0 RETURN e.v, e.s, e.g ORDER BY e.s DESC LIMIT 1",
                            {0}};
    case OP_MATCH:
        if (op->hub != ANY_HUB && op->key == 0)
            return (struct ask){"MATCH (:H {k: $a})-[e:R]->() RETURN e.v, e.s, e.g", {op->hub}};
        if (op->hub != ANY_HUB)
            return (struct ask){"MATCH (:H {k: $a})<-[e:R]-() RETURN e.v, e.s, e.g", {(op->hub + 1) % (int32_t)HUBS}};
        if (op->key != 0)
            return (struct ask){op->rel ? "UNWIND range($a, $b - 1) AS g MATCH ()-[e:R {g: g}]->() "
                                          "RETURN e.v, e.s, e.g"
                                        : "UNWIND range($a, $b - 1) AS g MATCH (e:E {g: g}) RETURN e.v, e.s, e.g",
                                {op->low, op->high}};
        if (op->rel)
            return (struct ask){one ? "MATCH ()-[e:R]->() WHERE e.g = $a RETURN e.v, e.s, e.g"
                                    : "MATCH ()-[e:R]->() WHERE e.g >= $a AND e.g < $b RETURN e.v, e.s, e.g",
                                {op->low, op->high}};
        return (struct ask){one ? "MATCH (e:E) WHERE e.g = $a RETURN e.v, e.s, e.g"
                                : "MATCH (e:E) WHERE e.g >= $a AND e.g < $b RETURN e.v, e.s, e.g",
                            {op->low, op->high}};
    case OP_INSERT:
        return (struct ask){op->rel ? "MATCH (a:H {k: $c}), (b:H {k: ($c + 1) % 6}) "
                                      "CREATE (a)-[e:R {v: $a, s: $b / 6, g: $b % 6}]->(b) RETURN e.v, e.s, e.g"
                                    : "CREATE (e:E {v: $a, s: $b / 6, g: $b % 6}) RETURN e.v, e.s, e.g",
                            {op->elem, op->stamp * 6ll + op->group, op->hub}};
    case OP_SET:
        return (struct ask){op->rel ? "MATCH ()-[e:R {v: $a}]->() SET e.g = (e.g + $b) % 6, e.s = $c "
                                      "RETURN e.v, e.s, e.g"
                                    : "MATCH (e:E {v: $a}) SET e.g = (e.g + $b) % 6, e.s = $c RETURN e.v, e.s, e.g",
                            {op->elem, op->shift, op->stamp}};
    case OP_DELETE:
        return (struct ask){op->rel ? "MATCH ()-[e:R {v: $a}]->() WITH e, e.v AS v, e.s AS s, e.g AS g "
                                      "DELETE e RETURN v, s, g"
                                    : "MATCH (e:E {v: $a}) WITH e, e.v AS v, e.s AS s, e.g AS g "
                                      "DELETE e RETURN v, s, g",
                            {op->elem}};
    }
    return (struct ask){0};
}

static_assert(HUBS == 6 && GROUPS == 6); /* the texts above */

/* ---- sessions ---- */

static bool session_begin(struct session *session, enum level level)
{
    cn_error error = {0};
    const uint32_t at = atomic_fetch_add_explicit(&history.n_txns, 1, memory_order_relaxed);
    if (at >= TXNS_MAX) return false;
    struct txn_record *txn = &history.txns[at];
    *txn = (struct txn_record){.level = level, .begin_from = tick()};
    static const uint32_t flags[] = {
        [LEVEL_SNAPSHOT] = 0, [LEVEL_SERIALIZABLE] = CN_TXN_SERIALIZABLE, [LEVEL_READ_ONLY] = CN_TXN_READ_ONLY};
    const cn_status status = cn_begin(session->conn, flags[level], &error);
    txn->begin_to = tick();
    session->txn = txn;
    if (status != CN_OK) printf("  begin: status %u, %s\n", status, cn_error_message(&error));
    return status == CN_OK;
}

/* Runs one op; a conflict rolls the transaction back, any other error breaks the session. */
static bool session_op(struct session *session, struct op op)
{
    struct txn_record *txn = session->txn;
    cn_error error = {0};
    if (txn->n_ops == OPS_MAX) return false;
    if (op.kind == OP_INSERT || op.kind == OP_SET)
        op.stamp = 1 + atomic_fetch_add_explicit(&history.n_stamps, 1, memory_order_relaxed);
    const struct ask ask = op_ask(&op);
    op.seen_at = session->seen_at;
    const cn_status status = ask_run(session, &ask, &op, &error);
    if (status == CN_OK) {
        if (op.kind == OP_SET && op.hit) op.group = history.seen[op.seen_at].group;
        txn->ops[txn->n_ops++] = op;
        return true;
    }
    txn->end_from = txn->end_to = tick();
    session->txn = nullptr;
    if (cn_rollback(session->conn) != CN_OK) return false;
    if (status == CN_ERR_CONFLICT || status == CN_ERR_SERIALIZATION) return true;
    printf("  status %u, %s: %s\n", status, cn_error_message(&error), ask.text);
    return false;
}

static bool session_end(struct session *session, bool commit)
{
    struct txn_record *txn = session->txn;
    session->txn = nullptr;
    cn_error error = {0};
    cn_commit_info info = {.struct_size = sizeof info};
    txn->end_from = tick();
    const cn_status status = commit ? cn_commit(session->conn, &info, &error) : cn_rollback(session->conn);
    txn->end_to = tick();
    if (status == CN_OK) {
        txn->committed = commit;
        txn->csn = info.csn;
        return true;
    }
    if (commit && (status == CN_ERR_CONFLICT || status == CN_ERR_SERIALIZATION)) {
        (void)cn_rollback(session->conn);
        return true;
    }
    printf("  commit: status %u, %s\n", status, cn_error_message(&error));
    return false;
}

static struct op op_match(bool rel, int32_t hub, int32_t low, int32_t high)
{
    return (struct op){.kind = OP_MATCH, .rel = rel, .hub = hub, .low = low, .high = high};
}

static struct op op_random(struct session *session)
{
    struct rng *rng = &session->rng;
    const bool rel = rng_percent(rng, 50);
    const uint32_t elems = atomic_load_explicit(&history.n_elems, memory_order_relaxed);
    const uint32_t kind = rng_below(rng, session->txn->level == LEVEL_READ_ONLY ? 6 : 11);
    if (kind == 0) return (struct op){.kind = OP_LIST, .key = rng_below(rng, LISTS)};
    if (kind == 1) return (struct op){.kind = OP_COUNT, .rel = rel};
    if (kind == 2) return (struct op){.kind = OP_LAST, .rel = rel};
    if (kind < 6) {
        if (rel && rng_percent(rng, 50)) {
            struct op op = op_match(true, (int32_t)rng_below(rng, HUBS), 0, GROUPS);
            op.key = rng_below(rng, 2);
            return op;
        }
        const int32_t low = (int32_t)rng_below(rng, GROUPS);
        struct op op = op_match(rel, ANY_HUB, low, low + 1 + (int32_t)rng_below(rng, 3));
        op.key = rng_percent(rng, 30);
        return op;
    }
    if (kind < 8)
        return (struct op){.kind = OP_APPEND,
                           .key = rng_below(rng, LISTS),
                           .elem = 1 + atomic_fetch_add_explicit(&history.n_stamps, 1, memory_order_relaxed)};
    const uint32_t elem = rng_below(rng, elems);
    if (kind < 10 && atomic_load_explicit(&history.elems[elem].ready, memory_order_acquire) != 0)
        return (struct op){.kind = kind == 8 ? OP_SET : OP_DELETE,
                           .rel = history.elems[elem].rel,
                           .elem = elem,
                           .shift = 1 + (int32_t)rng_below(rng, GROUPS - 1)};
    return op_insert(rel, (int32_t)rng_below(rng, HUBS), (int32_t)rng_below(rng, GROUPS));
}

/* The next call of the session's transactions; false when it has none left or is broken. */
static bool session_step(struct session *session)
{
    if (session->broken) return false;
    if (session->txn == nullptr) {
        if (session->txns_left == 0) return false;
        session->txns_left--;
        session->ops_left = 1 + rng_below(&session->rng, OPS_RANDOM);
        session->broken = !session_begin(session, rng_percent(&session->rng, 15) ? LEVEL_READ_ONLY : session->level);
    } else if (session->ops_left != 0) {
        session->ops_left--;
        session->broken = !session_op(session, op_random(session));
    } else {
        session->broken = !session_end(session, !rng_percent(&session->rng, 10));
    }
    return !session->broken;
}

/* ---- the check ---- */

static bool op_writes(const struct op *op)
{
    return op->hit && (op->kind == OP_APPEND || op->kind >= OP_INSERT);
}

static struct state op_state(const struct op *op)
{
    return (struct state){op->kind == OP_DELETE ? DELETED : op->group, op->stamp};
}

/* The versions of every element and list in the order of their commit numbers. */
static void versions_build(uint32_t n_txns)
{
    memset(history.n_appends, 0, sizeof history.n_appends);
    for (uint32_t id = 0; id < ELEMS_MAX; id++) history.elems[id].n = 0;
    history.n_order = 0;
    for (uint32_t t = 0; t < n_txns; t++) {
        struct txn_record *txn = &history.txns[t];
        for (uint32_t i = 0; i < txn->n_ops; i++) txn->writes |= op_writes(&txn->ops[i]);
        if (!txn->committed || !txn->writes) continue;
        uint32_t at = history.n_order++;
        for (; at > 0 && history.txns[history.order[at - 1]].csn > txn->csn; at--)
            history.order[at] = history.order[at - 1];
        history.order[at] = t;
    }
    for (uint32_t i = 0; i < history.n_order; i++) {
        const uint32_t t = history.order[i];
        const struct txn_record *txn = &history.txns[t];
        for (uint32_t k = 0; k < txn->n_ops; k++) {
            const struct op *op = &txn->ops[k];
            if (!op_writes(op)) continue;
            const struct version version = {.csn = txn->csn, .txn = t, .elem = op->elem, .state = op_state(op)};
            if (op->kind == OP_APPEND) {
                history.appends[op->key][history.n_appends[op->key]++] = version;
                continue;
            }
            struct elem *elem = &history.elems[op->elem];
            if (elem->n == 0 || elem->versions[elem->n - 1].txn != t) elem->n++;
            elem->versions[elem->n - 1] = version;
        }
    }
}

static uint32_t elems_n(void)
{
    return atomic_load_explicit(&history.n_elems, memory_order_relaxed);
}

/* The element before ops[at] of txn at the snapshot: the transaction's own last write (*own), else the last version at
 * or below the snapshot. *next is the place of the first version above it. */
static struct state elem_at(const struct txn_record *txn, uint32_t at, uint32_t id, uint64_t snapshot, bool *own,
                            uint32_t *next)
{
    const struct elem *elem = &history.elems[id];
    uint32_t n = 0;
    while (n < elem->n && elem->versions[n].csn <= snapshot) n++;
    *next = n;
    for (uint32_t i = at; i-- > 0;) {
        *own = txn->ops[i].kind >= OP_INSERT && op_writes(&txn->ops[i]) && txn->ops[i].elem == id;
        if (*own) return op_state(&txn->ops[i]);
    }
    *own = false;
    return n == 0 ? (struct state){DELETED, 0} : elem->versions[n - 1].state;
}

/* Whether op reads an element in this state. */
static bool op_sees(const struct op *op, uint32_t id, struct state state)
{
    const struct elem *elem = &history.elems[id];
    if (state.group == DELETED || elem->rel != op->rel) return false;
    if (op->kind == OP_COUNT) return true;
    if (op->kind == OP_SET || op->kind == OP_DELETE) return op->elem == id;
    if (op->hub != ANY_HUB) return elem->hub == op->hub;
    return state.group >= op->low && state.group < op->high;
}

/* Whether op would tell the two states of an element apart. */
static bool op_tells(const struct op *op, uint32_t id, struct state left, struct state right)
{
    const bool sees = op_sees(op, id, left);
    return sees != op_sees(op, id, right) || (sees && op->kind != OP_COUNT && left.stamp != right.stamp);
}

/* The element OP_LAST finds; ELEMS_MAX when there is none. */
static uint32_t last_at(const struct txn_record *txn, uint32_t at, uint64_t snapshot, struct state *last)
{
    uint32_t found = ELEMS_MAX, next = 0;
    bool own = false;
    *last = (struct state){DELETED, 0};
    for (uint32_t id = 0; id < elems_n(); id++) {
        const struct state state = elem_at(txn, at, id, snapshot, &own, &next);
        if (state.group == DELETED || history.elems[id].rel != txn->ops[at].rel || state.stamp <= last->stamp) continue;
        found = id;
        *last = state;
    }
    return found;
}

static bool list_agrees(const struct txn_record *txn, uint32_t at, uint64_t snapshot)
{
    const struct op *op = &txn->ops[at];
    const struct seen *seen = &history.seen[op->seen_at];
    uint32_t n = 0;
    for (; n < history.n_appends[op->key] && history.appends[op->key][n].csn <= snapshot; n++)
        if (n >= op->n_seen || seen[n].elem != history.appends[op->key][n].elem) return false;
    for (uint32_t i = 0; i <= at; i++) {
        const struct op *own = &txn->ops[i];
        if (own->kind != OP_APPEND || own->key != op->key) continue;
        if (n >= op->n_seen || seen[n++].elem != own->elem) return false;
    }
    return op->hit && n == op->n_seen;
}

static bool op_agrees(const struct txn_record *txn, uint32_t at, uint64_t snapshot)
{
    const struct op *op = &txn->ops[at];
    const struct seen *seen = &history.seen[op->seen_at];
    if (op->kind == OP_LIST || op->kind == OP_APPEND) return list_agrees(txn, at, snapshot);
    if (op->kind == OP_INSERT)
        return op->n_seen == 1 && seen->elem == op->elem && seen->stamp == op->stamp && seen->group == op->group;
    if (op->kind == OP_LAST) {
        struct state last;
        const uint32_t id = last_at(txn, at, snapshot, &last);
        if (id == ELEMS_MAX) return op->n_seen == 0;
        return op->n_seen == 1 && seen->elem == id && seen->stamp == last.stamp && seen->group == last.group;
    }
    uint32_t want = 0;
    for (uint32_t id = 0; id < elems_n(); id++) {
        bool own = false;
        uint32_t next = 0, found = 0;
        struct state state = elem_at(txn, at, id, snapshot, &own, &next);
        if (!op_sees(op, id, state)) continue;
        want++;
        if (op->kind == OP_COUNT) continue;
        if (op->kind == OP_SET) state = (struct state){(state.group + op->shift) % (int32_t)GROUPS, op->stamp};
        for (uint32_t i = 0; i < op->n_seen; i++)
            found += seen[i].elem == id && seen[i].stamp == state.stamp && seen[i].group == state.group;
        if (found != 1) return false;
    }
    return op->kind == OP_COUNT ? op->n_seen == 1 && seen->elem == want : op->n_seen == want;
}

static bool txn_agrees(const struct txn_record *txn, uint64_t snapshot)
{
    for (uint32_t i = 0; i < txn->n_ops; i++)
        if (!op_agrees(txn, i, snapshot)) return false;
    return true;
}

/* The highest snapshot every read of t agrees with, from the last commit that ended before t began to those that
 * started before its begin ended. */
static bool snapshot_find(uint32_t t)
{
    struct txn_record *txn = &history.txns[t];
    uint64_t low = 0;
    for (uint32_t i = 0; i < history.n_order; i++) {
        const struct txn_record *other = &history.txns[history.order[i]];
        if (other->end_to < txn->begin_from) low = other->csn;
    }
    bool found = txn_agrees(txn, low);
    txn->snapshot = low;
    for (uint32_t i = 0; i < history.n_order; i++) {
        const struct txn_record *other = &history.txns[history.order[i]];
        if (other->csn <= low || other->end_from > txn->begin_to || !txn_agrees(txn, other->csn)) continue;
        if (txn->committed && txn->writes && other->csn >= txn->csn) continue;
        found = true;
        txn->snapshot = other->csn;
    }
    return found;
}

/* First committer wins: no version of what t wrote lies between its snapshot and its commit. */
static bool writes_first(uint32_t t)
{
    const struct txn_record *txn = &history.txns[t];
    for (uint32_t i = 0; txn->committed && i < txn->n_ops; i++) {
        const struct op *op = &txn->ops[i];
        if (!op_writes(op)) continue;
        const bool list = op->kind == OP_APPEND;
        const struct version *versions = list ? history.appends[op->key] : history.elems[op->elem].versions;
        const uint32_t n = list ? history.n_appends[op->key] : history.elems[op->elem].n;
        for (uint32_t v = 0; v < n; v++)
            if (versions[v].csn > txn->snapshot && versions[v].csn < txn->csn) return false;
    }
    return true;
}

static void edge(uint64_t *edges, uint32_t from, uint32_t to)
{
    if (from != to) edges[from] |= 1ull << to;
}

static void list_edges(uint64_t *edges, uint32_t t, uint32_t key)
{
    for (uint32_t v = 0; v < history.n_appends[key]; v++) {
        const struct version *version = &history.appends[key][v];
        if (version->csn > history.txns[t].snapshot) {
            edge(edges, t, version->txn);
            return;
        }
        edge(edges, version->txn, t);
    }
}

/* Another transaction changes the answer when it writes the element found or gives an element a higher stamp. */
static bool last_changes(const struct version *version, const struct op *op, uint32_t found, struct state last)
{
    if (version->elem == found) return true;
    return history.elems[version->elem].rel == op->rel && version->state.group != DELETED &&
           version->state.stamp > last.stamp;
}

static void last_edges(uint64_t *edges, uint32_t t, uint32_t at)
{
    const struct txn_record *txn = &history.txns[t];
    struct state last;
    bool own = false;
    uint32_t next = 0;
    const uint32_t found = last_at(txn, at, txn->snapshot, &last);
    if (found != ELEMS_MAX) (void)elem_at(txn, at, found, txn->snapshot, &own, &next);
    if (found != ELEMS_MAX && !own) edge(edges, history.elems[found].versions[next - 1].txn, t);
    const struct version *first = nullptr;
    for (uint32_t id = 0; id < elems_n(); id++)
        for (uint32_t v = 0; v < history.elems[id].n; v++) {
            const struct version *version = &history.elems[id].versions[v];
            if (version->csn <= txn->snapshot || version->txn == t || (first != nullptr && version->csn >= first->csn))
                continue;
            if (last_changes(version, &txn->ops[at], found, last)) first = version;
        }
    if (first != nullptr) edge(edges, t, first->txn);
}

/* The dependencies of t's reads: from the writer of a version it was shown, and to the writer of the first later one
 * that would have changed the answer. */
static void read_edges(uint64_t *edges, uint32_t t)
{
    const struct txn_record *txn = &history.txns[t];
    for (uint32_t i = 0; i < txn->n_ops; i++) {
        const struct op *op = &txn->ops[i];
        if (op->kind == OP_LIST || op->kind == OP_APPEND) list_edges(edges, t, op->key);
        if (op->kind == OP_LAST) last_edges(edges, t, i);
        if (op->kind <= OP_APPEND || op->kind == OP_LAST || op->kind == OP_INSERT) continue;
        for (uint32_t id = 0; id < elems_n(); id++) {
            const struct elem *elem = &history.elems[id];
            bool own = false;
            uint32_t next = 0;
            const struct state state = elem_at(txn, i, id, txn->snapshot, &own, &next);
            if (own) continue;
            if (op->kind != OP_COUNT && op_sees(op, id, state)) edge(edges, elem->versions[next - 1].txn, t);
            while (next < elem->n && !op_tells(op, id, state, elem->versions[next].state)) next++;
            if (next < elem->n) edge(edges, t, elem->versions[next].txn);
        }
    }
}

/* Takes away the members no other member points to until none is left; those that stay are on or behind a cycle. The
 * edges are those of versions in their order, of reads, and from a transaction that ended before another began. */
static bool cyclic(uint32_t n_txns, uint64_t members)
{
    uint64_t edges[TXNS_MAX] = {0};
    for (uint32_t key = 0; key < LISTS; key++)
        for (uint32_t v = 1; v < history.n_appends[key]; v++)
            edge(edges, history.appends[key][v - 1].txn, history.appends[key][v].txn);
    for (uint32_t id = 0; id < elems_n(); id++)
        for (uint32_t v = 1; v < history.elems[id].n; v++)
            edge(edges, history.elems[id].versions[v - 1].txn, history.elems[id].versions[v].txn);
    for (uint32_t t = 0; t < n_txns; t++) {
        if ((members >> t & 1) == 0) continue;
        read_edges(edges, t);
        for (uint32_t other = 0; other < n_txns; other++)
            if (history.txns[t].end_to < history.txns[other].begin_from) edge(edges, t, other);
    }
    for (;;) {
        uint64_t reached = 0;
        for (uint32_t t = 0; t < n_txns; t++)
            if (members >> t & 1) reached |= edges[t];
        if ((members & reached) == members) return members != 0;
        members &= reached;
    }
}

struct verdict {
    const char *wrong;     /* why no snapshot isolation; null when sound */
    uint32_t txn;          /* the one it was found in */
    bool cyclic;           /* the serializable and the reading transactions */
    bool any_level_cyclic; /* all committed ones */
};

static struct verdict history_check(void)
{
    const uint32_t n_txns = atomic_load_explicit(&history.n_txns, memory_order_relaxed);
    struct verdict verdict = {0};
    versions_build(n_txns);
    uint64_t strict = 0, all = 0;
    for (uint32_t t = 0; t < n_txns; t++) {
        const struct txn_record *txn = &history.txns[t];
        const bool found = snapshot_find(t);
        if (verdict.wrong == nullptr && (!found || !writes_first(t))) {
            verdict.wrong = found ? "it wrote over a version newer than its snapshot" : "no snapshot gives its reads";
            verdict.txn = t;
        }
        if (!txn->committed) continue;
        all |= 1ull << t;
        if (txn->level == LEVEL_SERIALIZABLE || !txn->writes) strict |= 1ull << t;
    }
    verdict.cyclic = cyclic(n_txns, strict);
    verdict.any_level_cyclic = cyclic(n_txns, all);
    return verdict;
}

static void history_print(const struct verdict *verdict)
{
    static const char *const kinds[] = {"list", "append", "match", "count", "last", "insert", "set", "delete"};
    static const char *const levels[] = {"snapshot", "serializable", "read only"};
    if (verdict->wrong != nullptr) printf("  t%u: %s\n", verdict->txn, verdict->wrong);
    if (verdict->cyclic) printf("  the serializable and reading transactions hold a cycle\n");
    for (uint32_t t = 0; t < atomic_load_explicit(&history.n_txns, memory_order_relaxed); t++) {
        const struct txn_record *txn = &history.txns[t];
        printf("  t%u %s, %s, csn %llu, snapshot %llu, clock %u %u %u %u\n", t, levels[txn->level],
               txn->committed ? "committed" : "ended", (unsigned long long)txn->csn, (unsigned long long)txn->snapshot,
               txn->begin_from, txn->begin_to, txn->end_from, txn->end_to);
        for (uint32_t i = 0; i < txn->n_ops; i++) {
            const struct op *op = &txn->ops[i];
            const struct ask ask = op_ask(op);
            printf("    %s %lld %lld %lld: %s:", kinds[op->kind], (long long)ask.values[0], (long long)ask.values[1],
                   (long long)ask.values[2], ask.text);
            for (uint32_t k = 0; k < op->n_seen; k++) {
                const struct seen *seen = &history.seen[op->seen_at + k];
                printf(" %u/%u/%d", seen->elem, seen->stamp, seen->group);
            }
            printf("\n");
        }
    }
}

/* ---- the runs ---- */

struct bench {
    cn_db db;
    struct session sessions[SESSIONS_MAX + 1]; /* the last one reads at the end */
    uint32_t n;
};

static bool bench_open(struct bench *bench, const char *path, uint32_t n, bool indexed)
{
    static const char *const indexes[] = {
        "CREATE CONSTRAINT FOR (n:K) REQUIRE n.k IS UNIQUE",
        "CREATE INDEX FOR (n:H) ON (n.k)",
        "CREATE INDEX FOR (e:E) ON (e.v)",
        "CREATE INDEX FOR (e:E) ON (e.g)",
        "CREATE INDEX FOR (e:E) ON (e.s)",
        "CREATE INDEX FOR ()-[e:R]-() ON (e.v)",
        "CREATE INDEX FOR ()-[e:R]-() ON (e.g)",
        "CREATE INDEX FOR ()-[e:R]-() ON (e.s)",
    };
    memset(&history, 0, sizeof history);
    *bench = (struct bench){.n = n};
    if (db_open_at(path, &bench->db) != CN_OK) return false;
    for (uint32_t i = 0; i <= SESSIONS_MAX; i++) {
        struct session *session = &bench->sessions[i];
        session->seen_at = i * (SEEN_MAX / (SESSIONS_MAX + 1));
        session->seen_end = session->seen_at + SEEN_MAX / (SESSIONS_MAX + 1);
        if ((i < n || i == SESSIONS_MAX) && cn_connect(bench->db, &session->conn, nullptr) != CN_OK) return false;
    }
    cn_conn conn = bench->sessions[0].conn;
    if (exec_text(conn, "UNWIND range(0, 3) AS k CREATE (:K {k: k, l: ''})") != CN_OK ||
        exec_text(conn, "UNWIND range(0, 5) AS k CREATE (:H {k: k})") != CN_OK)
        return false;
    for (uint32_t i = 0; indexed && i < sizeof indexes / sizeof *indexes; i++)
        if (exec_text(conn, indexes[i]) != CN_OK) return false;
    return true;
}

static_assert(LISTS == 4); /* the range above */

/* What is there at the end, read by one more transaction; then the check. */
static bool bench_close(struct bench *bench, struct verdict *verdict)
{
    struct session *session = &bench->sessions[SESSIONS_MAX];
    bool good = session_begin(session, LEVEL_READ_ONLY);
    for (uint32_t key = 0; good && key < LISTS; key++)
        good = session_op(session, (struct op){.kind = OP_LIST, .key = key});
    for (uint32_t rel = 0; good && rel < 2; rel++)
        good = session_op(session, op_match(rel == 1, ANY_HUB, 0, GROUPS)) &&
               session_op(session, (struct op){.kind = OP_COUNT, .rel = rel == 1});
    good = good && session_end(session, true);
    for (uint32_t i = 0; i <= SESSIONS_MAX; i++) {
        good = good && !bench->sessions[i].broken;
        if (bench->sessions[i].conn.v != 0) good = cn_disconnect(bench->sessions[i].conn) == CN_OK && good;
    }
    good = cn_close(bench->db) == CN_OK && good;
    *verdict = history_check();
    if (!good || verdict->wrong != nullptr || verdict->cyclic) history_print(verdict);
    return good;
}

static bool first_elements(struct session *session, struct rng *rng, uint32_t n)
{
    if (!session_begin(session, LEVEL_SNAPSHOT)) return false;
    for (uint32_t i = 0; i < n; i++)
        if (!session_op(session, op_insert(i % 2 == 1, (int32_t)rng_below(rng, HUBS), (int32_t)rng_below(rng, GROUPS))))
            return false;
    return session_end(session, true);
}

static int session_run(void *arg)
{
    while (session_step(arg)) {
    }
    return 0;
}

enum mix : uint8_t { MIX_SNAPSHOT, MIX_SERIALIZABLE, MIX_BOTH, MIXES };

/* One history of up to 62 transactions: calls of 2 to 4 sessions in a random order from one thread, or each session on
 * its own thread. */
static bool history_run(uint64_t seed, enum mix mix, bool threads, struct verdict *verdict, uint32_t *committed)
{
    struct rng rng = {seed};
    struct bench bench;
    char path[CN_TEST_PATH];
    scratch_path(path, sizeof path, "history");
    const uint32_t n = 2 + rng_below(&rng, SESSIONS_MAX - 1);
    if (!bench_open(&bench, threads ? path : ":memory:", n, rng_percent(&rng, 60)) ||
        !first_elements(&bench.sessions[0], &rng, 16))
        return false;
    for (uint32_t i = 0; i < n; i++) {
        struct session *session = &bench.sessions[i];
        session->rng.state = rng_next(&rng);
        session->txns_left = (TXNS_MAX - 2) / n;
        const bool strict = mix == MIX_SERIALIZABLE || (mix == MIX_BOTH && i % 2 == 0);
        session->level = strict ? LEVEL_SERIALIZABLE : LEVEL_SNAPSHOT;
    }
    if (threads) {
        cn_test_thread *started_threads[SESSIONS_MAX];
        uint32_t started = 0;
        for (; started < n; started++) {
            started_threads[started] = cn_test_thread_start(session_run, &bench.sessions[started]);
            if (started_threads[started] == nullptr) break;
        }
        for (uint32_t i = 0; i < started; i++) (void)cn_test_thread_wait(started_threads[i], UINT32_MAX, nullptr);
        if (started != n) return false;
    } else {
        for (uint32_t running = (1u << n) - 1; running != 0;) {
            const uint32_t i = rng_below(&rng, n);
            if ((running >> i & 1) != 0 && !session_step(&bench.sessions[i])) running &= ~(1u << i);
        }
    }
    const bool good = bench_close(&bench, verdict);
    for (uint32_t i = 0; i < history.n_order; i++)
        *committed += history.txns[history.order[i]].level == LEVEL_SERIALIZABLE;
    if (threads) cn_test_remove(path);
    return good;
}

/* A row less in any answer of the last transaction is found out. */
static bool falsified_found(void)
{
    struct txn_record *last = &history.txns[atomic_load_explicit(&history.n_txns, memory_order_relaxed) - 1];
    for (uint32_t i = 0; i < last->n_ops; i++) {
        struct op *op = &last->ops[i];
        if (op->n_seen == 0) continue;
        op->n_seen--;
        const bool found = history_check().wrong != nullptr;
        op->n_seen++;
        if (!found) return false;
    }
    return history_check().wrong == nullptr;
}

CN_TEST(x_txn_history)
{
    static const char *const names[] = {"snapshot", "serializable", "mixed"};
    const uint64_t seed = oracle_env("CN_ORACLE_SEED", 1);
    const uint32_t rounds = (uint32_t)oracle_env("CN_ORACLE_ROUNDS", 30);
    for (uint32_t mix = 0; mix < MIXES; mix++) {
        uint32_t cycles = 0, committed = 0;
        for (uint32_t i = 0; i < rounds; i++) {
            struct verdict verdict = {0};
            const uint64_t run = seed + i * 1000003ull + mix;
            const bool threads = i % 5 == 4;
            const bool good = history_run(run, (enum mix)mix, threads, &verdict, &committed) &&
                              verdict.wrong == nullptr && !verdict.cyclic;
            if (!good)
                printf("  %s, seed %llu%s\n", names[mix], (unsigned long long)run, threads ? ", on threads" : "");
            CN_CHECK(good && falsified_found());
            cycles += verdict.any_level_cyclic;
        }
        printf("  %s: %u histories, %u with a cycle over all levels, %u serializable writers committed\n", names[mix],
               rounds, cycles, committed);
        // Snapshot isolation lets cycles through, so histories without one would prove nothing for the other level.
        CN_CHECK(mix == MIX_SNAPSHOT ? cycles > 0 : committed > 0);
        CN_CHECK(mix != MIX_SERIALIZABLE || cycles == 0);
    }
}

/* ---- write skew through every read ---- */

enum skew_read : uint8_t {
    READ_LIST,
    READ_EQUAL,
    READ_RANGE,
    READ_EACH,
    READ_COUNT,
    READ_LAST,
    READ_OUT,
    READ_IN,
    SKEW_READS
};
enum skew_change : uint8_t { CHANGE_APPEND, CHANGE_INSERT, CHANGE_INTO, CHANGE_OUT_OF, CHANGE_DELETE, SKEW_CHANGES };

/* Whether both sides' changes of this kind change what the read answers. */
static bool skew_applies(enum skew_read read, bool rel, enum skew_change change)
{
    if (read == READ_LIST) return change == CHANGE_APPEND && !rel;
    if (change == CHANGE_APPEND || ((read == READ_OUT || read == READ_IN) && !rel)) return false;
    if (read == READ_COUNT) return change == CHANGE_INSERT || change == CHANGE_DELETE;
    return read != READ_LAST || change != CHANGE_DELETE;
}

static struct op skew_read_op(enum skew_read read, bool rel, uint32_t side)
{
    switch (read) {
    case READ_LIST: return (struct op){.kind = OP_LIST, .key = side};
    case READ_COUNT: return (struct op){.kind = OP_COUNT, .rel = rel};
    case READ_LAST: return (struct op){.kind = OP_LAST, .rel = rel};
    case READ_OUT: return op_match(true, 0, 0, GROUPS);
    case READ_IN: {
        struct op op = op_match(true, 0, 0, GROUPS);
        op.key = 1;
        return op;
    }
    case READ_EACH: {
        struct op op = op_match(rel, ANY_HUB, 0, 2);
        op.key = 1;
        return op;
    }
    case READ_EQUAL: return op_match(rel, ANY_HUB, 0, 1);
    default: return op_match(rel, ANY_HUB, 0, 2);
    }
}

/* Elements 0 and 1 are in group 0, elements 2 and 3 in group 5. */
static struct op skew_change_op(enum skew_change change, bool rel, uint32_t side)
{
    switch (change) {
    case CHANGE_APPEND: return (struct op){.kind = OP_APPEND, .key = 1 - side, .elem = 1 + side};
    case CHANGE_INSERT: return op_insert(rel, 0, 0);
    case CHANGE_INTO: return (struct op){.kind = OP_SET, .rel = rel, .elem = 2 + side, .shift = 1};
    case CHANGE_OUT_OF: return (struct op){.kind = OP_SET, .rel = rel, .elem = side, .shift = 3};
    default: return (struct op){.kind = OP_DELETE, .rel = rel, .elem = side};
    }
}

/* Two transactions read the same, then each changes what the other read; late: the second after the first
 * commits. */
static bool skew_run(enum level level, enum skew_read read, bool rel, enum skew_change change, bool indexed, bool late,
                     struct verdict *verdict, uint32_t *committed)
{
    struct bench bench;
    if (!bench_open(&bench, ":memory:", 2, indexed)) return false;
    struct session *first = &bench.sessions[0], *second = &bench.sessions[1];
    bool good = session_begin(first, LEVEL_SNAPSHOT);
    for (uint32_t i = 0; good && i < 4; i++) good = session_op(first, op_insert(rel, 0, i < 2 ? 0 : 5));
    good = good && session_end(first, true) && session_begin(first, level) && session_begin(second, level) &&
           session_op(first, skew_read_op(read, rel, 0)) && session_op(second, skew_read_op(read, rel, 1)) &&
           session_op(first, skew_change_op(change, rel, 0));
    if (good && !late) good = session_op(second, skew_change_op(change, rel, 1));
    good = good && first->txn != nullptr && session_end(first, true);
    if (good && late) good = session_op(second, skew_change_op(change, rel, 1));
    if (good && second->txn != nullptr) good = session_end(second, true);
    good = bench_close(&bench, verdict) && good;
    *committed = (uint32_t)history.txns[1].committed + history.txns[2].committed;
    return good;
}

CN_TEST(x_txn_skew_paths)
{
    static const char *const reads[] = {"list", "equality", "range", "each", "count", "last", "out", "in"};
    static const char *const changes[] = {"append", "insert", "set into", "set out of", "delete"};
    uint32_t runs = 0;
    for (uint32_t i = 0; i < (uint32_t)SKEW_READS * (uint32_t)SKEW_CHANGES * 16; i++) {
        const bool rel = i & 1, indexed = i & 2, late = i & 4;
        const enum level level = i & 8 ? LEVEL_SERIALIZABLE : LEVEL_SNAPSHOT;
        const enum skew_read read = (enum skew_read)(i / 16 / SKEW_CHANGES);
        const enum skew_change change = (enum skew_change)(i / 16 % SKEW_CHANGES);
        if (!skew_applies(read, rel, change)) continue;
        struct verdict verdict = {0};
        uint32_t committed = 0;
        const bool ran = skew_run(level, read, rel, change, indexed, late, &verdict, &committed);
        const bool right = level == LEVEL_SNAPSHOT ? committed == 2 && verdict.any_level_cyclic
                                                   : committed == 1 && !verdict.any_level_cyclic;
        if (!ran || !right || verdict.wrong != nullptr)
            printf("  %s of %s, %s%s%s, %s: %u committed\n", reads[read], rel ? "relationships" : "nodes",
                   changes[change], indexed ? ", indexed" : "", late ? ", late" : "",
                   level == LEVEL_SNAPSHOT ? "snapshot" : "serializable", committed);
        CN_CHECK(ran && right && verdict.wrong == nullptr);
        runs++;
    }
    printf("  %u runs\n", runs);
}
