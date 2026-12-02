/* Breadth-first state search shared by the models. */
#ifndef CN_MODEL_STATE_SEARCH_H
#define CN_MODEL_STATE_SEARCH_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The including model defines model_state (a struct with no padding, so states compare and hash
   as bytes), MODEL_NAME, MODEL_MAX_ACTS and MODEL_MAX_STATES (a power of two), then implements: */
static int model_acts(const model_state *, uint32_t *);
static const char *model_apply(const model_state *, uint32_t, model_state *); /* NULL or a violation */
static const char *model_check(const model_state *, const uint32_t *, int);   /* NULL or a violation */
static void model_print(const model_state *, uint32_t);

#ifndef CN_MODEL_BROKEN
#define CN_MODEL_BROKEN 0
#endif

static model_state search_state[MODEL_MAX_STATES];
static uint32_t search_parent[MODEL_MAX_STATES];
static uint32_t search_via[MODEL_MAX_STATES];
static uint32_t search_slot[2 * MODEL_MAX_STATES]; /* index + 1; load at most one half */

static uint64_t search_hash(const model_state *s)
{
    const unsigned char *p = (const unsigned char *)s;
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < sizeof *s; i++) h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h ^ (h >> 29);
}

/* Adds s as state n unless already seen; returns false when seen. */
static int search_add(const model_state *s, uint32_t n)
{
    uint32_t mask = 2 * MODEL_MAX_STATES - 1, i = (uint32_t)search_hash(s) & mask;
    for (; search_slot[i]; i = (i + 1) & mask)
        if (memcmp(&search_state[search_slot[i] - 1], s, sizeof *s) == 0) return 0;
    search_state[n] = *s;
    search_slot[i] = n + 1;
    return 1;
}

static int search_fail(uint32_t at, const char *msg)
{
    static uint32_t path[MODEL_MAX_STATES];
    uint32_t d = 0;
    for (uint32_t i = at; i; i = search_parent[i]) path[d++] = i;
    printf("FAIL %s: %s\ntrace (%u steps):\n", MODEL_NAME, msg, d);
    for (uint32_t k = d; k-- > 0;) {
        printf("  %3u. ", d - k);
        model_print(&search_state[search_parent[path[k]]], search_via[path[k]]);
        printf("\n");
    }
    return 1;
}

/* Explores every state reachable from init. Returns 0, 1 on a violation, 2 when the table is full. */
static int search_run(const model_state *init, uint32_t *explored)
{
    uint32_t tail = 1;
    memset(search_slot, 0, sizeof search_slot);
    search_add(init, 0);
    for (uint32_t head = 0; head < tail; head++) {
        uint32_t acts[MODEL_MAX_ACTS];
        int n = model_acts(&search_state[head], acts);
        const char *msg = model_check(&search_state[head], acts, n);
        if (msg) return search_fail(head, msg);
        for (int i = 0; i < n; i++) {
            model_state next;
            memset(&next, 0, sizeof next);
            msg = model_apply(&search_state[head], acts[i], &next);
            if (tail == MODEL_MAX_STATES) {
                printf("FAIL %s: state table full at %u states\n", MODEL_NAME, tail);
                return 2;
            }
            /* cppcheck-suppress knownConditionTrueFalse ; constant only in a model whose model_apply never fails */
            if (!msg && !search_add(&next, tail)) continue;
            search_parent[tail] = head;
            search_via[tail] = acts[i];
            /* cppcheck-suppress knownConditionTrueFalse ; constant only in a model whose model_apply never fails */
            if (msg) return search_fail(tail, msg); /* the failing state is shown by its trace only */
            tail++;
        }
    }
    *explored = tail;
    return 0;
}

#endif
