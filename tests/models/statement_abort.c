/* Statement failure, abort-only transactions, status and recovery. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { OP_PUT = 1, OP_ADD = 2 };

enum { K_READ, K_PUT1, K_PUT2, K_PUT_TWICE, K_ADD1, K_ADD_TWICE, K_COUNT };

static const uint8_t k_nw[K_COUNT] = {0, 1, 1, 2, 1, 2};
static const uint8_t k_op[K_COUNT][2] = {{0, 0},           {OP_PUT, 0}, {OP_PUT, 0},
                                         {OP_PUT, OP_PUT}, {OP_ADD, 0}, {OP_ADD, OP_ADD}};
static const uint8_t k_val[K_COUNT][2] = {{0, 0}, {1, 0}, {2, 0}, {1, 2}, {1, 0}, {1, 1}};

enum {
    A_BEGIN_SMALL,
    A_BEGIN_BIG,
    A_STMT_BEGIN,
    A_APPEND = A_STMT_BEGIN + K_COUNT,
    A_INSTALL,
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

static const char *const a_name[A_COUNT] = {"begin small",     "begin big",
                                            "stmt begin read", "stmt begin put1",
                                            "stmt begin put2", "stmt begin put twice",
                                            "stmt begin add1", "stmt begin add twice",
                                            "append",          "install",
                                            "stmt fail",       "stmt end",
                                            "commit",          "rollback",
                                            "checkpoint",      "crash",
                                            "replay step",     "repair"};

typedef struct {
    uint8_t tx_n, base0, base1, vis0, vis1, ref0, ref1, recovering, rp, w0, w1;
    /* the running transaction, cleared as one block */
    uint8_t tx_active, tx_big, tx_abort, in_stmt, stmts, kind, pos, stage, sdirty;
    uint8_t v0[2], v1[2], rl_n, rl_op[4], rl_val[4], rf0, rf1;
    /* the log, cleared as one block */
    uint8_t lg_n, lg_len[2], lg_op[2][4], lg_val[2][4];
} model_state;

#define MODEL_NAME       "statement_abort"
#define MODEL_MAX_ACTS   A_COUNT
#define MODEL_MAX_STATES (1u << 22)
#include "state_search.h"

static void apply_rec(uint8_t *k0, uint8_t *k1, uint8_t op, uint8_t val)
{
    if (op == OP_PUT)
        *k0 = val;
    else
        *k1 = (uint8_t)(*k1 + val);
}

static void clear_tx(model_state *s)
{
    memset(&s->tx_active, 0, offsetof(model_state, lg_n) - offsetof(model_state, tx_active));
}

static void clear_log(model_state *s)
{
    memset(&s->lg_n, 0, sizeof *s - offsetof(model_state, lg_n));
}

/* Returns true when the action is enabled; writes the successor state to o. */
static bool step(const model_state *in, uint32_t a, model_state *o)
{
    *o = *in;

    if (a == A_BEGIN_SMALL || a == A_BEGIN_BIG) {
        if (in->recovering || in->tx_active || in->tx_n >= 2) return false;
        o->tx_n = (uint8_t)(in->tx_n + 1);
        o->tx_active = 1;
        o->tx_big = (uint8_t)(a == A_BEGIN_BIG);
        return true;
    }

    if (a >= A_STMT_BEGIN && a < A_APPEND) {
        if (!in->tx_active || in->in_stmt || in->stmts >= 2 || in->tx_abort) return false;
        o->in_stmt = 1;
        o->kind = (uint8_t)(a - A_STMT_BEGIN);
        o->stmts = (uint8_t)(in->stmts + 1);
        return true;
    }

    if (a == A_APPEND) {
        if (!in->in_stmt || in->stage != 0 || in->pos >= k_nw[in->kind]) return false;
        o->rl_op[in->rl_n] = k_op[in->kind][in->pos];
        o->rl_val[in->rl_n] = k_val[in->kind][in->pos];
        o->rl_n = (uint8_t)(in->rl_n + 1);
        o->stage = 1;
        o->sdirty = 1;
        return true;
    }

    if (a == A_INSTALL) {
        if (!in->in_stmt || in->stage != 1) return false;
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
        if (!in->in_stmt) return false;
        o->in_stmt = 0;
        o->kind = 0;
        o->pos = 0;
        o->stage = 0;
        o->sdirty = 0;
#if !CN_MODEL_BROKEN /* broken: a failed statement that wrote leaves its transaction usable */
        if (in->sdirty) o->tx_abort = 1;
#endif
        return true;
    }

    if (a == A_STMT_END) {
        if (!in->in_stmt || in->pos != k_nw[in->kind]) return false;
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
        if (!in->tx_active || in->in_stmt || in->tx_abort) return false;
        uint8_t n0 = in->vis0;
        uint8_t n1 = (uint8_t)(in->vis1 + in->v1[0] + in->v1[1]);
        if (in->v0[1] != 0)
            n0 = in->v0[1];
        else if (in->v0[0] != 0)
            n0 = in->v0[0];
        if (in->tx_big) {
            /* Transactions past BATCH_PAYLOAD_MAX take the checkpoint path; their records are not logged. */
            o->base0 = n0;
            o->base1 = n1;
            clear_log(o);
        } else {
            uint8_t i = in->lg_n;
            o->lg_len[i] = in->rl_n;
            memcpy(o->lg_op[i], in->rl_op, sizeof in->rl_op);
            memcpy(o->lg_val[i], in->rl_val, sizeof in->rl_val);
            o->lg_n = (uint8_t)(i + 1);
        }
        o->vis0 = n0;
        o->vis1 = n1;
        if (in->rf0 != 0) o->ref0 = in->rf0;
        o->ref1 = (uint8_t)(in->ref1 + in->rf1);
        clear_tx(o);
        return true;
    }

    if (a == A_ROLLBACK) {
        if (!in->tx_active || in->in_stmt) return false;
        clear_tx(o);
        return true;
    }

    if (a == A_CHECKPOINT) {
        if (in->recovering || in->in_stmt) return false;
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
        if (!in->recovering || in->rp >= in->lg_n) return false;
        for (uint8_t j = 0; j < in->lg_len[in->rp]; j++)
            apply_rec(&o->w0, &o->w1, in->lg_op[in->rp][j], in->lg_val[in->rp][j]);
        o->rp = (uint8_t)(in->rp + 1);
        return true;
    }

    if (a == A_REPAIR) {
        if (!in->recovering || in->rp != in->lg_n) return false;
        o->base0 = in->w0;
        o->base1 = in->w1;
        o->vis0 = o->base0;
        o->vis1 = o->base1;
        clear_log(o);
        o->rp = 0;
        o->w0 = 0;
        o->w1 = 0;
        o->recovering = 0;
        return true;
    }

    return false;
}

static int model_acts(const model_state *s, uint32_t *acts)
{
    int n = 0;
    model_state next;
    for (uint32_t a = 0; a < A_COUNT; a++)
        if (step(s, a, &next)) acts[n++] = a;
    return n;
}

static const char *model_apply(const model_state *s, uint32_t a, model_state *out)
{
    step(s, a, out);
    return NULL;
}

static const char *model_check(const model_state *s, const uint32_t *, int)
{
    uint8_t r0 = s->base0;
    uint8_t r1 = s->base1;
    for (uint8_t i = 0; i < s->lg_n; i++)
        for (uint8_t j = 0; j < s->lg_len[i]; j++) apply_rec(&r0, &r1, s->lg_op[i][j], s->lg_val[i][j]);
    if (r0 != s->ref0 || r1 != s->ref1) return "the durable image plus the log does not replay to the committed values";
    if (!s->recovering && (s->vis0 != s->ref0 || s->vis1 != s->ref1))
        return "the visible values differ from the committed values";
    return NULL;
}

static void model_print(const model_state *, uint32_t a)
{
    printf("%s", a_name[a]);
}

int main(void)
{
    model_state init = {0};
    uint32_t n = 0;
    int r = search_run(&init, &n);
    if (r == 0) printf("statement_abort: %u states explored, no violation\n", n);
    return r;
}
