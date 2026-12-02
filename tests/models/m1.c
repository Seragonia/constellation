/* Checkpoint and recovery: two root slots, the epoch log, crashes and a full disk. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NTX 3
#define LOGCAP 2
#define NPAGE 4
#define MAXSTARTS 4
#define MAXCRASH 2
#define MAXFULL 2
#define NOPAGE 255

#define MODEL_NAME "m1"
#define MODEL_MAX_ACTS 64
#define MODEL_MAX_STATES (1u << 22)

enum { ST_IDLE, ST_BEGUN, ST_WRITTEN, ST_SYNCED, ST_ACKED };
enum { W_NONE, W_BATCH, W_ROOT };
enum { PATH_LOG, PATH_CKPT };
enum { BAD_OVW = 1, BAD_PGW = 2, BAD_CSN = 4 };

enum {
    K_BEGIN, K_ABORT, K_LOGW, K_LOGS, K_ACK, K_CKSTART, K_C2, K_C3, K_C4, K_C5,
    K_C6W, K_C6S, K_C7W, K_C7S, K_C8, K_CRASH, K_RBEGIN, K_RW2, K_RS2, K_RSKIP2,
    K_RW3, K_RS3, K_RSKIP3, K_RDONE, K_FULL, K_FREED, K_NKINDS
};

struct root { uint8_t gen, ck, le, img; };
struct slot { uint8_t valid; struct root r; };
struct rec { uint8_t ep, csn, dur; };
struct txn { uint8_t st, path, csn; };

typedef struct {
    uint8_t alive, E, next_csn, pub, starts, full, ftog, crashes, bad;
    struct slot slot[2];
    struct rec lg[LOGCAP];
    struct txn tx[NTX];
    /* lost in a crash: everything from wstate to the end */
    uint8_t wstate, wslot, wtxn, lpos, resv;
    uint8_t ck, ck_txn, ck_page, ck_ckpt, ck_le; /* ck_txn is the transaction + 1, 0 for none */
    uint8_t rphase, rslot, rtop;
    struct root wroot, rnew;
} model_state;

static void forget_volatile(model_state *s)
{
    memset(&s->wstate, 0, sizeof *s - offsetof(model_state, wstate));
}

#include "bfs.h"

static uint8_t u8(int v) { return (uint8_t)v; }

static bool root_eq(const struct root *a, const struct root *b)
{
    return a->gen == b->gen && a->ck == b->ck && a->le == b->le && a->img == b->img;
}

/* Index of the valid slot with the higher generation, slot 0 on a tie, or -1 if none is valid. */
static int newest(const model_state *s)
{
    bool v0 = s->slot[0].valid, v1 = s->slot[1].valid;
    if (v0 && v1)
        return s->slot[1].r.gen > s->slot[0].r.gen ? 1 : 0;
    if (v0)
        return 0;
    if (v1)
        return 1;
    return -1;
}

static bool named(const model_state *s, uint8_t ep)
{
    for (int i = 0; i < 2; i++)
        if (s->slot[i].valid && s->slot[i].r.le == ep)
            return true;
    return false;
}

static uint8_t reach(const model_state *s)
{
    uint8_t m = 0;
    for (int i = 0; i < 2; i++)
        if (s->slot[i].valid)
            m = (uint8_t)(m | (1u << s->slot[i].r.img));
    return m;
}

static uint8_t free_page(const model_state *s)
{
    unsigned taken = (unsigned)(reach(s) | s->resv);
    for (uint8_t p = 0; p < NPAGE; p++)
        if (!(taken & (1u << p)))
            return p;
    return NOPAGE;
}

static uint8_t durmax(const model_state *s)
{
    uint8_t m = 0;
    for (int i = 0; i < 2; i++)
        if (s->slot[i].valid && s->slot[i].r.ck > m)
            m = s->slot[i].r.ck;
    for (int j = 0; j < LOGCAP; j++)
        if (s->lg[j].ep != 0 && s->lg[j].dur && s->lg[j].csn > m)
            m = s->lg[j].csn;
    return m;
}

/* The commits a root reaches: its image (csn 1 to ck) plus the durable batches of its epoch that
   follow in order. */
static uint32_t chain(const model_state *s, const struct root *r, uint8_t *k, uint8_t *top)
{
    uint32_t m = (1u << (r->ck + 1)) - 2u;
    uint8_t expect = u8(r->ck + 1);
    *k = 0;
    for (int j = 0; j < LOGCAP; j++) {
        const struct rec *x = &s->lg[j];
        if (x->ep != r->le || !x->dur || x->csn != expect)
            break;
        m |= 1u << expect;
        expect++;
        (*k)++;
    }
    *top = u8(expect - 1);
    return m;
}

static uint32_t recmask(const model_state *s)
{
    int n = newest(s);
    uint8_t k, top;
    if (n < 0)
        return 0;
    return chain(s, &s->slot[n].r, &k, &top);
}

static bool need_write(const model_state *s, uint8_t idx)
{
    return !(s->slot[idx].valid && root_eq(&s->slot[idx].r, &s->rnew));
}

static void finish(model_state *o)
{
    if (o->ck_txn) {
        o->tx[o->ck_txn - 1].st = ST_ACKED;
        o->pub = o->tx[o->ck_txn - 1].csn;
    }
}

/* Applies an action if it is enabled in s; returns false and leaves o unspecified otherwise. */
static bool step(const model_state *s, uint32_t code, model_state *o)
{
    uint8_t kind = u8((int)(code / 16)), arg = u8((int)(code % 16));
    *o = *s;
    switch (kind) {
    case K_BEGIN: {
        uint8_t t = u8(arg / 2);
        if (!s->alive || s->tx[t].st != ST_IDLE || s->starts >= MAXSTARTS)
            return false;
        o->tx[t].st = ST_BEGUN;
        o->tx[t].path = u8(arg % 2);
        o->starts++;
        return true;
    }
    case K_ABORT:
        if (!s->alive || arg >= NTX || s->tx[arg].st != ST_BEGUN || !s->full || s->ck_txn == arg + 1)
            return false;
        o->tx[arg].st = ST_IDLE;
        return true;
    case K_LOGW: {
        uint8_t idx = s->lpos, csn = s->next_csn;
        if (!s->alive || arg >= NTX || s->tx[arg].st != ST_BEGUN || s->tx[arg].path != PATH_LOG)
            return false;
        if ((s->ck != 0 && s->ck != 1) || s->wstate != W_NONE || idx >= LOGCAP)
            return false;
        if (csn <= durmax(s))
            o->bad = u8(o->bad | BAD_CSN);
        if (s->lg[idx].ep != 0 && named(s, s->lg[idx].ep))
            o->bad = u8(o->bad | BAD_OVW);
        o->lg[idx] = (struct rec){ .ep = s->E, .csn = csn, .dur = 0 };
        o->lpos = u8(idx + 1);
        o->next_csn = u8(csn + 1);
        o->wstate = W_BATCH;
        o->wtxn = arg;
        o->tx[arg].st = ST_WRITTEN;
        o->tx[arg].csn = csn;
        return true;
    }
    case K_LOGS:
        if (!s->alive || s->wstate != W_BATCH)
            return false;
        o->lg[s->lpos - 1].dur = 1;
        o->wstate = W_NONE;
        o->tx[s->wtxn].st = ST_SYNCED;
        o->pub = s->tx[s->wtxn].csn;
        return true;
    case K_ACK:
        if (!s->alive || arg >= NTX || s->tx[arg].st != ST_SYNCED)
            return false;
        o->tx[arg].st = ST_ACKED;
        return true;
    case K_CKSTART: {
        int cktx = -1;
        if (!s->alive || s->ck != 0 || s->wstate != W_NONE || s->full)
            return false;
        for (int t = 0; t < NTX; t++)
            if (s->tx[t].st == ST_BEGUN && s->tx[t].path == PATH_CKPT) {
                cktx = t;
                break;
            }
        if (s->lpos == 0 && cktx < 0)
            return false;
        uint8_t p = free_page(s);
        if (p == NOPAGE)
            return false;
        o->ck = 1;
        o->ck_page = p;
        o->ck_txn = u8(cktx + 1);
        o->resv = (uint8_t)(1u << p);
        return true;
    }
    case K_C2:
        if (!s->alive || s->ck != 1 || s->wstate != W_NONE)
            return false;
        o->ck = 2;
        if (s->ck_txn) {
            uint8_t csn = s->next_csn;
            if (csn <= durmax(s))
                o->bad = u8(o->bad | BAD_CSN);
            o->next_csn = u8(csn + 1);
            o->tx[s->ck_txn - 1].st = ST_WRITTEN;
            o->tx[s->ck_txn - 1].csn = csn;
        }
        return true;
    case K_C3:
        if (!s->alive || s->ck != 2)
            return false;
        o->ck_ckpt = u8(s->ck_txn ? s->next_csn - 1 : s->pub);
        o->ck_le = u8(s->E + 1);
        o->ck = 3;
        return true;
    case K_C4:
        if (!s->alive || s->ck != 3)
            return false;
        if (reach(s) & (1u << s->ck_page))
            o->bad = u8(o->bad | BAD_PGW);
        o->ck = 4;
        return true;
    case K_C5:
        if (!s->alive || s->ck != 4)
            return false;
        o->ck = 5;
        return true;
    case K_C6W: {
        int n = newest(s);
        bool both = s->slot[0].valid && s->slot[1].valid;
        if (!s->alive || s->ck != 5 || s->wstate != W_NONE || n < 0)
            return false;
        o->wslot = u8((both && s->slot[0].r.gen == s->slot[1].r.gen) ? 0 : (n == 0 ? 1 : 0));
        o->wroot.gen = u8(s->slot[n].r.gen + 1);
        o->wroot.ck = s->ck_ckpt;
        o->wroot.le = s->ck_le;
        o->wroot.img = s->ck_page;
        o->wstate = W_ROOT;
        o->ck = 6;
        return true;
    }
    case K_C6S:
        if (!s->alive || s->ck != 6 || s->wstate != W_ROOT)
            return false;
        o->slot[s->wslot].valid = 1;
        o->slot[s->wslot].r = s->wroot;
        o->wstate = W_NONE;
#if CN_MODEL_BROKEN
        /* Broken: C7 skipped, so C8 runs while the other slot still holds the old root. */
        o->ck = 9;
        finish(o);
#else
        o->ck = 7;
#endif
        return true;
    case K_C7W:
        if (!s->alive || s->ck != 7 || s->wstate != W_NONE)
            return false;
        o->wslot = u8(1 - s->wslot);
        o->wstate = W_ROOT;
        o->ck = 8;
        return true;
    case K_C7S:
        if (!s->alive || s->ck != 8 || s->wstate != W_ROOT)
            return false;
        o->slot[s->wslot].valid = 1;
        o->slot[s->wslot].r = s->wroot;
        o->wstate = W_NONE;
        o->ck = 9;
        finish(o);
        return true;
    case K_C8:
        if (!s->alive || s->ck != 9)
            return false;
        forget_volatile(o); /* nothing else is in flight here */
        o->E = s->ck_le;
        return true;
    case K_CRASH: {
        uint8_t rv = u8(arg / 2), bv = u8(arg % 2);
        if (!(s->alive || s->rphase > 0) || s->crashes >= MAXCRASH)
            return false;
        if (s->wstate != W_ROOT && rv != 0)
            return false;
        if (s->wstate != W_BATCH && bv != 0)
            return false;
        if (s->wstate == W_ROOT) {
            if (rv == 1) {
                o->slot[s->wslot].valid = 1;
                o->slot[s->wslot].r = s->wroot;
            } else if (rv == 2) {
                o->slot[s->wslot].valid = 0;
            }
        } else if (s->wstate == W_BATCH) {
            if (bv == 1)
                o->lg[s->lpos - 1].dur = 1;
            else
                o->lg[s->lpos - 1] = (struct rec){ 0 };
        }
        forget_volatile(o);
        o->alive = 0;
        o->crashes++;
        for (int t = 0; t < NTX; t++)
            if (o->tx[t].st != ST_ACKED)
                o->tx[t] = (struct txn){ 0 };
        return true;
    }
    case K_RBEGIN: {
        int n = newest(s);
        uint8_t k, top, p = NOPAGE;
        if (s->alive || s->rphase != 0 || n < 0)
            return false;
        (void)chain(s, &s->slot[n].r, &k, &top);
        if (k > 0) {
            if (s->full)
                return false;
            p = free_page(s);
            if (p == NOPAGE)
                return false;
        }
        o->rslot = u8(n);
        o->rtop = top;
        o->rnew = s->slot[n].r;
        if (k > 0) {
            o->resv = (uint8_t)(1u << p);
            o->rnew = (struct root){ .gen = u8(o->rnew.gen + 1), .ck = top, .le = u8(o->rnew.le + 1), .img = p };
        }
        o->rphase = 1;
        return true;
    }
    case K_RW2: {
        uint8_t other = u8(1 - s->rslot);
        if (s->alive || s->rphase != 1 || !need_write(s, other))
            return false;
        o->wstate = W_ROOT;
        o->wslot = other;
        o->wroot = s->rnew;
        o->rphase = 2;
        return true;
    }
    case K_RSKIP2: {
        uint8_t other = u8(1 - s->rslot);
        if (s->alive || s->rphase != 1 || need_write(s, other))
            return false;
        o->rphase = 3;
        return true;
    }
    case K_RS2:
        if (s->alive || s->rphase != 2 || s->wstate != W_ROOT)
            return false;
        o->slot[s->wslot].valid = 1;
        o->slot[s->wslot].r = s->wroot;
        o->wstate = W_NONE;
        o->rphase = 3;
        return true;
    case K_RW3:
        if (s->alive || s->rphase != 3 || !need_write(s, s->rslot))
            return false;
        o->wstate = W_ROOT;
        o->wslot = s->rslot;
        o->wroot = s->rnew;
        o->rphase = 4;
        return true;
    case K_RSKIP3:
        if (s->alive || s->rphase != 3 || need_write(s, s->rslot))
            return false;
        o->rphase = 5;
        return true;
    case K_RS3:
        if (s->alive || s->rphase != 4 || s->wstate != W_ROOT)
            return false;
        o->slot[s->wslot].valid = 1;
        o->slot[s->wslot].r = s->wroot;
        o->wstate = W_NONE;
        o->rphase = 5;
        return true;
    case K_RDONE:
        if (s->alive || s->rphase != 5)
            return false;
        forget_volatile(o);
        o->alive = 1;
        o->E = s->rnew.le;
        o->next_csn = u8(s->rtop + 1);
        o->pub = s->rtop;
        return true;
    case K_FULL:
        if (s->full || s->ftog >= MAXFULL)
            return false;
        o->full = 1;
        o->ftog++;
        return true;
    case K_FREED:
        if (!s->full)
            return false;
        o->full = 0;
        return true;
    default:
        return false;
    }
}

static uint32_t arg_count(int kind)
{
    if (kind == K_BEGIN)
        return 2 * NTX;
    if (kind == K_ABORT || kind == K_LOGW || kind == K_ACK)
        return NTX;
    if (kind == K_CRASH)
        return 6;
    return 1;
}

static int model_acts(const model_state *s, uint32_t *acts)
{
    model_state scratch;
    int n = 0;
    for (int k = 0; k < K_NKINDS; k++)
        for (uint32_t a = 0; a < arg_count(k); a++) {
            uint32_t code = (uint32_t)k * 16u + a;
            if (step(s, code, &scratch))
                acts[n++] = code;
        }
    return n;
}

static const char *model_apply(const model_state *s, uint32_t act, model_state *out)
{
    step(s, act, out);
    return NULL;
}

static const char *model_check(const model_state *s, const uint32_t *, int)
{
    if (s->bad & BAD_OVW)
        return "a log block of an epoch named by a durable root was overwritten";
    if (s->bad & BAD_PGW)
        return "a page reachable from a durable root was written";
    if (s->bad & BAD_CSN)
        return "a csn of a durable commit was issued again";

    uint32_t ack = 0;
    for (int t = 0; t < NTX; t++)
        if (s->tx[t].st == ST_ACKED)
            ack |= 1u << s->tx[t].csn;
    if (ack & ~recmask(s))
        return "an acknowledged commit is missing from the durable state";

    return NULL;
}

static void model_print(const model_state *before, uint32_t act)
{
    static const char *const names[K_NKINDS] = {
        "begin", "abort", "log_write", "log_sync", "ack", "ckpt_start", "c2_hold_queue",
        "c3_freeze", "c4_flush", "c5_sync", "c6_write_root", "c6_sync_root", "c7_write_root",
        "c7_sync_root", "c8_release", "crash", "recover_begin", "r10_write_2", "r10_sync_2",
        "r10_skip_2", "r10_write_3", "r10_sync_3", "r10_skip_3", "recover_done", "disk_full",
        "space_freed"
    };
    uint32_t kind = act / 16, arg = act % 16;
    (void)before;
    if (kind == K_BEGIN)
        printf("begin(txn %u, %s)", arg / 2, arg % 2 ? "ckpt" : "log");
    else if (kind == K_CRASH)
        printf("crash(root %u, batch %u)", arg / 2, arg % 2);
    else if (kind == K_ABORT || kind == K_LOGW || kind == K_ACK)
        printf("%s(txn %u)", names[kind], arg);
    else
        printf("%s", names[kind]);
}

static model_state initial(void)
{
    model_state s = { 0 };
    s.alive = 1;
    for (int i = 0; i < 2; i++) {
        s.slot[i].valid = 1;
        s.slot[i].r = (struct root){ .gen = 1, .ck = 0, .le = 1, .img = 0 };
    }
    s.E = 1;
    s.next_csn = 1;
    return s;
}

int main(void)
{
    model_state init = initial();
    uint32_t explored = 0;
    int rc = bfs_run(&init, &explored);
    if (rc == 0)
        printf("%s: %u states explored, no violation\n", MODEL_NAME, explored);
    return rc;
}
