/* M3 status and statements (07-mvcc.md, 08-log-recovery.md, 24-testing.md). Two transactions,
   each with at most two statements of at most two writes. K0 is a PUT key taking 1 or 2; K1 is a
   MERGE_SUM key taking +1 per write. The durable image holds committed values only: uncommitted
   versions are invisible after recovery (07-mvcc.md, visibility rule 2), so a checkpoint does not
   store them. Replayed transactions get fresh ids (08-log-recovery.md R9); their values go into the
   image, so only the original ids are tracked here. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef CN_MODEL_BROKEN
#define CN_MODEL_BROKEN 0
#endif

#define QUEUE_MAX ((uint32_t)1 << 22)
#define TABLE_SIZE ((uint32_t)1 << 23)
#define INVARIANTS 6

enum { OP_PUT = 1, OP_ADD = 2 };

enum { K_READ, K_PUT1, K_PUT2, K_PUT_TWICE, K_ADD1, K_ADD_TWICE, K_COUNT };

static const uint8_t k_nw[K_COUNT] = {0, 1, 1, 2, 1, 2};
static const uint8_t k_op[K_COUNT][2] = {
    {0, 0}, {OP_PUT, 0}, {OP_PUT, 0}, {OP_PUT, OP_PUT}, {OP_ADD, 0}, {OP_ADD, OP_ADD}};
static const uint8_t k_val[K_COUNT][2] = {
    {0, 0}, {1, 0}, {2, 0}, {1, 2}, {1, 0}, {1, 1}};

enum {
    A_BEGIN_SMALL,
    A_BEGIN_BIG,
    A_STMT_BEGIN,
    A_APPEND = A_STMT_BEGIN + K_COUNT,
    A_INSTALL,
    A_INSTALL_RESTART,
    A_STMT_FAIL,
    A_STMT_END,
    A_COMMIT,
    A_ROLLBACK,
    A_CHECKPOINT,
    A_CRASH,
    A_REPLAY_STEP,
    A_REPAIR,
    A_COUNT
};

static const char *const a_name[A_COUNT] = {
    "begin small", "begin big", "stmt begin read", "stmt begin put1", "stmt begin put2",
    "stmt begin put twice", "stmt begin add1", "stmt begin add twice", "append", "install",
    "install restart", "stmt fail", "stmt end", "commit", "rollback", "checkpoint", "crash",
    "replay step", "repair"};

struct m3 {
    uint8_t tx_n;
    uint8_t tx_active, tx_big, tx_abort, tx_dirty;
    uint8_t in_stmt, stmts, kind, pos, stage, sdirty;
    uint8_t v0[2], v1[2];
    uint8_t rl_n, rl_op[4], rl_val[4];
    uint8_t rf0, rf1;
    uint8_t base0, base1;
    uint8_t vis0, vis1;
    uint8_t ref0, ref1;
    uint8_t recovering, rp, w0, w1;
    uint8_t lg_n, lg_id[2], lg_len[2];
    uint8_t lg_op[2][4], lg_val[2][4];
    uint8_t st[2];
    uint8_t cm;
    uint8_t tainted;
};

static struct m3 queue[QUEUE_MAX];
static uint32_t parent[QUEUE_MAX];
static uint8_t via[QUEUE_MAX];
static uint32_t table[TABLE_SIZE];
static uint8_t path[QUEUE_MAX];

static void apply_rec(uint8_t *k0, uint8_t *k1, uint8_t op, uint8_t val) {
    if (op == OP_PUT)
        *k0 = val;
    else
        *k1 = (uint8_t)(*k1 + val);
}

static void clear_tx(struct m3 *s) {
    s->tx_active = 0;
    s->tx_big = 0;
    s->tx_abort = 0;
    s->tx_dirty = 0;
    s->in_stmt = 0;
    s->stmts = 0;
    s->kind = 0;
    s->pos = 0;
    s->stage = 0;
    s->sdirty = 0;
    memset(s->v0, 0, sizeof s->v0);
    memset(s->v1, 0, sizeof s->v1);
    s->rl_n = 0;
    memset(s->rl_op, 0, sizeof s->rl_op);
    memset(s->rl_val, 0, sizeof s->rl_val);
    s->rf0 = 0;
    s->rf1 = 0;
}

static void clear_log(struct m3 *s) {
    s->lg_n = 0;
    memset(s->lg_id, 0, sizeof s->lg_id);
    memset(s->lg_len, 0, sizeof s->lg_len);
    memset(s->lg_op, 0, sizeof s->lg_op);
    memset(s->lg_val, 0, sizeof s->lg_val);
}

/* Returns true when the action is enabled; writes the successor state to o. */
static bool step(const struct m3 *in, unsigned a, struct m3 *o) {
    *o = *in;

    if (a == A_BEGIN_SMALL || a == A_BEGIN_BIG) {
        if (in->recovering || in->tx_active || in->tx_n >= 2)
            return false;
        o->tx_n = (uint8_t)(in->tx_n + 1);
        o->tx_active = 1;
        o->tx_big = (uint8_t)(a == A_BEGIN_BIG);
        return true;
    }

    if (a >= A_STMT_BEGIN && a < A_APPEND) {
        if (!in->tx_active || in->in_stmt || in->stmts >= 2 || in->tx_abort)
            return false;
        o->in_stmt = 1;
        o->kind = (uint8_t)(a - A_STMT_BEGIN);
        o->stmts = (uint8_t)(in->stmts + 1);
        return true;
    }

    if (a == A_APPEND) {
        if (!in->in_stmt || in->stage != 0 || in->pos >= k_nw[in->kind])
            return false;
        o->rl_op[in->rl_n] = k_op[in->kind][in->pos];
        o->rl_val[in->rl_n] = k_val[in->kind][in->pos];
        o->rl_n = (uint8_t)(in->rl_n + 1);
        o->stage = 1;
        o->sdirty = 1;
        return true;
    }

    if (a == A_INSTALL || a == A_INSTALL_RESTART) {
        if (!in->in_stmt || in->stage != 1)
            return false;
        /* A buffer-miss restart happens before the entry changes, so it leaves the state as it was. */
        if (a == A_INSTALL_RESTART)
            return in->pos == 1;
        uint8_t idx = (uint8_t)(in->stmts - 1);
        uint8_t op = k_op[in->kind][in->pos];
        uint8_t val = k_val[in->kind][in->pos];
        if (op == OP_PUT)
            o->v0[idx] = val;
        else
            o->v1[idx] = (uint8_t)(in->v1[idx] + val);
        o->stage = 0;
        o->pos = (uint8_t)(in->pos + 1);
        return true;
    }

    if (a == A_STMT_FAIL) {
        if (!in->in_stmt)
            return false;
        o->in_stmt = 0;
        o->kind = 0;
        o->pos = 0;
        o->stage = 0;
        o->sdirty = 0;
        if (in->sdirty) {
            o->tx_dirty = 1;
#if CN_MODEL_BROKEN
            /* Broken: a failed statement that wrote leaves its transaction usable (abort-only is not set). */
#else
            o->tx_abort = 1;
#endif
        }
        return true;
    }

    if (a == A_STMT_END) {
        if (!in->in_stmt || in->pos != k_nw[in->kind])
            return false;
        for (uint8_t i = 0; i < k_nw[in->kind]; i++) {
            if (k_op[in->kind][i] == OP_PUT)
                o->rf0 = k_val[in->kind][i];
            else
                o->rf1 = (uint8_t)(o->rf1 + 1);
        }
        o->in_stmt = 0;
        o->kind = 0;
        o->pos = 0;
        o->stage = 0;
        o->sdirty = 0;
        return true;
    }

    if (a == A_COMMIT) {
        if (!in->tx_active || in->in_stmt || in->tx_abort)
            return false;
        uint8_t n0 = in->vis0;
        uint8_t n1 = (uint8_t)(in->vis1 + in->v1[0] + in->v1[1]);
        if (in->v0[1] != 0)
            n0 = in->v0[1];
        else if (in->v0[0] != 0)
            n0 = in->v0[0];
        o->tainted = (uint8_t)(in->tainted | in->tx_dirty);
        if (in->tx_big) {
            /* Transactions past BATCH_PAYLOAD_MAX take the checkpoint path; their records are not logged. */
            o->base0 = n0;
            o->base1 = n1;
            clear_log(o);
        } else {
            uint8_t i = in->lg_n;
            o->lg_id[i] = in->tx_n;
            o->lg_len[i] = in->rl_n;
            memcpy(o->lg_op[i], in->rl_op, sizeof in->rl_op);
            memcpy(o->lg_val[i], in->rl_val, sizeof in->rl_val);
            o->lg_n = (uint8_t)(i + 1);
        }
        o->vis0 = n0;
        o->vis1 = n1;
        if (in->rf0 != 0)
            o->ref0 = in->rf0;
        o->ref1 = (uint8_t)(in->ref1 + in->rf1);
        o->st[in->tx_n - 1] = 1;
        o->cm = (uint8_t)(in->cm | (1u << (in->tx_n - 1)));
        clear_tx(o);
        return true;
    }

    if (a == A_ROLLBACK) {
        if (!in->tx_active || in->in_stmt)
            return false;
        clear_tx(o);
        return true;
    }

    if (a == A_CHECKPOINT) {
        if (in->recovering || in->in_stmt)
            return false;
        o->base0 = in->vis0;
        o->base1 = in->vis1;
        clear_log(o);
        return true;
    }

    if (a == A_CRASH) {
        clear_tx(o);
        o->vis0 = 0;
        o->vis1 = 0;
        o->recovering = 1;
        o->rp = 0;
        o->w0 = in->base0;
        o->w1 = in->base1;
        return true;
    }

    if (a == A_REPLAY_STEP) {
        if (!in->recovering || in->rp >= in->lg_n)
            return false;
        for (uint8_t j = 0; j < in->lg_len[in->rp]; j++)
            apply_rec(&o->w0, &o->w1, in->lg_op[in->rp][j], in->lg_val[in->rp][j]);
        o->rp = (uint8_t)(in->rp + 1);
        return true;
    }

    /* A replayed transaction's status moves to its fresh id as committed (R9); the original id is outcome-only. */
    if (a == A_REPAIR) {
        if (!in->recovering || in->rp != in->lg_n)
            return false;
        o->base0 = in->w0;
        o->base1 = in->w1;
        o->vis0 = o->base0;
        o->vis1 = o->base1;
        for (uint8_t i = 0; i < in->lg_n; i++)
            o->st[in->lg_id[i] - 1] = 2;
        clear_log(o);
        o->rp = 0;
        o->w0 = 0;
        o->w1 = 0;
        o->recovering = 0;
        return true;
    }

    return false;
}

/* Returns the name of the violated invariant, or NULL. */
static const char *check(const struct m3 *s) {
    uint8_t r0 = s->base0;
    uint8_t r1 = s->base1;
    for (uint8_t i = 0; i < s->lg_n; i++)
        for (uint8_t j = 0; j < s->lg_len[i]; j++)
            apply_rec(&r0, &r1, s->lg_op[i][j], s->lg_val[i][j]);
    if (r0 != s->ref0 || r1 != s->ref1)
        return "the durable image plus the log does not replay to the committed values";
    if (!s->recovering && (s->vis0 != s->ref0 || s->vis1 != s->ref1))
        return "the visible values differ from the committed values";
    if (s->tainted)
        return "a committed transaction contains a failed statement's write";
    if (s->tx_dirty && !s->tx_abort)
        return "a failed writing statement did not make its transaction abort-only";
    if (s->tx_abort && !s->tx_dirty)
        return "a transaction is abort-only without a failed writing statement";
    for (uint8_t i = 0; i < 2; i++)
        if (((s->cm >> i) & 1) && s->st[i] == 0)
            return "a committed id has no status";
    return NULL;
}

static uint32_t hash_state(const struct m3 *s) {
    const uint8_t *p = (const uint8_t *)s;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *s; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static bool table_find(const struct m3 *s, uint32_t *slot) {
    uint32_t h = hash_state(s) & (TABLE_SIZE - 1);
    while (table[h] != 0) {
        if (memcmp(&queue[table[h] - 1], s, sizeof *s) == 0)
            return true;
        h = (h + 1) & (TABLE_SIZE - 1);
    }
    *slot = h;
    return false;
}

static void report(uint32_t idx, const char *what) {
    uint32_t depth = 0;
    for (uint32_t i = idx; i != 0; i = parent[i])
        path[depth++] = via[i];
    printf("violated: %s\n", what);
    printf("trace (%u actions):\n", depth);
    for (uint32_t k = 0; k < depth; k++)
        printf("  %u. %s\n", k + 1, a_name[path[depth - 1 - k]]);
}

int main(void) {
    struct m3 init;
    memset(&init, 0, sizeof init);
    queue[0] = init;
    parent[0] = 0;
    via[0] = 0;
    uint32_t slot = 0;
    table_find(&init, &slot);
    table[slot] = 1;
    uint32_t head = 0;
    uint32_t tail = 1;
    const char *bad = check(&init);
    if (bad != NULL) {
        report(0, bad);
        return 1;
    }
    while (head < tail) {
        uint32_t cur = head++;
        for (unsigned a = 0; a < A_COUNT; a++) {
            struct m3 nxt;
            if (!step(&queue[cur], a, &nxt))
                continue;
            if (table_find(&nxt, &slot))
                continue;
            if (tail == QUEUE_MAX) {
                fprintf(stderr, "m3: state limit reached\n");
                return 2;
            }
            queue[tail] = nxt;
            parent[tail] = cur;
            via[tail] = (uint8_t)a;
            table[slot] = tail + 1;
            bad = check(&nxt);
            if (bad != NULL) {
                report(tail, bad);
                return 1;
            }
            tail++;
        }
    }
    printf("m3: %u states explored, %d invariants checked, no violation\n", tail, INVARIANTS);
    return 0;
}
