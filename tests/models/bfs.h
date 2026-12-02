/* Breadth-first state search shared by the models. */
#ifndef CN_MODEL_BFS_H
#define CN_MODEL_BFS_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The including model defines model_state (a struct with no padding, so states compare and hash
   as bytes), MODEL_NAME, MODEL_MAX_ACTS and MODEL_MAX_STATES (a power of two), then implements: */
static int model_acts(const model_state *, uint32_t *acts);
static const char *model_apply(const model_state *, uint32_t act, model_state *out); /* NULL or a violation */
static const char *model_check(const model_state *, const uint32_t *acts, int n);    /* NULL or a violation */
static void model_print(const model_state *before, uint32_t act);

#ifndef CN_MODEL_BROKEN
#define CN_MODEL_BROKEN 0
#endif

static model_state bfs_state[MODEL_MAX_STATES];
static uint32_t bfs_parent[MODEL_MAX_STATES];
static uint32_t bfs_via[MODEL_MAX_STATES];
static uint32_t bfs_slot[2 * MODEL_MAX_STATES]; /* index + 1; load at most one half */

static uint64_t bfs_hash(const model_state *s)
{
    const unsigned char *p = (const unsigned char *)s;
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < sizeof *s; i++) h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h ^ (h >> 29);
}

/* Adds s as state n unless already seen; returns false when seen. */
static int bfs_add(const model_state *s, uint32_t n)
{
    uint32_t mask = 2 * MODEL_MAX_STATES - 1, i = (uint32_t)bfs_hash(s) & mask;
    for (; bfs_slot[i]; i = (i + 1) & mask)
        if (memcmp(&bfs_state[bfs_slot[i] - 1], s, sizeof *s) == 0) return 0;
    bfs_state[n] = *s;
    bfs_slot[i] = n + 1;
    return 1;
}

static int bfs_fail(uint32_t at, const char *msg)
{
    static uint32_t path[MODEL_MAX_STATES];
    uint32_t d = 0;
    for (uint32_t i = at; i; i = bfs_parent[i]) path[d++] = i;
    printf("FAIL %s: %s\ntrace (%u steps):\n", MODEL_NAME, msg, d);
    for (uint32_t k = d; k-- > 0;) {
        printf("  %3u. ", d - k);
        model_print(&bfs_state[bfs_parent[path[k]]], bfs_via[path[k]]);
        printf("\n");
    }
    return 1;
}

/* Explores every state reachable from init. Returns 0, 1 on a violation, 2 when the table is full. */
static int bfs_run(const model_state *init, uint32_t *explored)
{
    uint32_t tail = 1;
    memset(bfs_slot, 0, sizeof bfs_slot);
    bfs_add(init, 0);
    for (uint32_t head = 0; head < tail; head++) {
        uint32_t acts[MODEL_MAX_ACTS];
        int n = model_acts(&bfs_state[head], acts);
        const char *msg = model_check(&bfs_state[head], acts, n);
        if (msg) return bfs_fail(head, msg);
        for (int i = 0; i < n; i++) {
            model_state next;
            memset(&next, 0, sizeof next);
            msg = model_apply(&bfs_state[head], acts[i], &next);
            if (tail == MODEL_MAX_STATES) {
                printf("FAIL %s: state table full at %u states\n", MODEL_NAME, tail);
                return 2;
            }
            if (!msg && !bfs_add(&next, tail)) continue;
            bfs_parent[tail] = head;
            bfs_via[tail] = acts[i];
            if (msg) return bfs_fail(tail, msg); /* the failing state is shown by its trace only */
            tail++;
        }
    }
    *explored = tail;
    return 0;
}

#endif
