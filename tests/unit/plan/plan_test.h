/* Helpers for the plan tests: an arena over the tmp test space, hand-built plans, and the shape of a plan as text. */
#ifndef CN_PLAN_TEST_H
#define CN_PLAN_TEST_H

#include "plan_internal.h"
#include "tmp/tmp_test.h"

#include <stdarg.h>

struct plan_test {
    struct tmp_test base;
    struct plan_arena arena;
};

static inline cn_status plan_test_start(struct plan_test *test, uint64_t temp_max_bytes)
{
    *test = (struct plan_test){0};
    CN_TRY(tmp_test_start(&test->base, 1, temp_max_bytes));
    test->base.ctx.runtime = test->base.base.runtime;
    return plan_arena_open(&test->arena, &test->base.ctx);
}

static inline void plan_test_close_body(void *arg, uint32_t, int *)
{
    plan_arena_close(&((struct plan_test *)arg)->arena);
}

/* Closes the arena on a worker. True when every extent went back. */
static inline bool plan_test_close(struct plan_test *test)
{
    return buf_test_run(&test->base.base, 1, plan_test_close_body, test) && tmp_test_balanced(&test->base, 0);
}

static inline void plan_test_stop(struct plan_test *test)
{
    (void)plan_test_close(test);
    tmp_test_stop(&test->base);
}

/* An effect entry for plan_test_node: the kind, the id, and whether it is written. */
struct plan_test_effect {
    uint8_t kind;
    bool write;
    uint64_t id;
};

/* A node of oper with n_children children (plan_refs), then n_effects struct plan_test_effect, all as varargs. */
static inline plan_ref plan_test_node(struct plan_test *test, uint16_t oper, uint32_t n_children, uint32_t n_effects,
                                      ...)
{
    plan_ref node = 0;
    if (plan_node_new(&test->arena, oper, &node) != CN_OK) return 0;
    va_list args;
    va_start(args, n_effects);
    for (uint32_t i = 0; i < n_children; i++) {
        plan_ref child = va_arg(args, plan_ref);
        if (child == 0 || plan_node_child_add(&test->arena, node, child) != CN_OK) node = 0;
    }
    for (uint32_t i = 0; i < n_effects && node != 0; i++) {
        struct plan_test_effect effect = va_arg(args, struct plan_test_effect);
        if (plan_effect_add(&test->arena, node, effect.write, effect.kind, effect.id) != CN_OK) node = 0;
    }
    va_end(args);
    return node;
}

static inline void plan_test_set(struct plan_test *test, plan_ref node, uint8_t row_order)
{
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&test->arena, node, &pinned) != CN_OK) return;
    pinned->row_order = row_order;
    plan_node_unpin(&test->arena, node);
}

struct plan_test_shape {
    char text[1024];
    size_t len;
};

/* Appends "<depth><OpName>" or "<depth>Eager<reason>" for each row, separated by spaces. */
static inline cn_status plan_test_shape_row(void *ctx, const struct plan_explain_row *row)
{
    struct plan_test_shape *shape = ctx;
    int n = snprintf(shape->text + shape->len, sizeof shape->text - shape->len, "%s%u%.*s", shape->len ? " " : "",
                     row->depth, (int)row->op_name.len, (const char *)row->op_name.ptr);
    if (n > 0) shape->len += (size_t)n;
    if (row->op == PLAN_OP_EAGER) {
        n = snprintf(shape->text + shape->len, sizeof shape->text - shape->len, "%u", row->eager_reason);
        if (n > 0) shape->len += (size_t)n;
    }
    return CN_OK;
}

/* Places the Eagers, validates, and compares the shape with want. */
static inline bool plan_test_shape_is(struct plan_test *test, plan_ref root, const char *want)
{
    struct plan_test_shape shape = {0};
    struct base_error error;
    if (plan_place_eager(&test->arena, root) != CN_OK || plan_validate(&test->arena, root, &error) != CN_OK)
        return false;
    if (plan_explain(&test->arena, root, 0, plan_test_shape_row, &shape) != CN_OK) return false;
    if (strcmp(shape.text, want) == 0) return true;
    printf("  shape: %s\n  want:  %s\n", shape.text, want);
    return false;
}

#define PT_READ(kind, id)  ((struct plan_test_effect){PLAN_EFFECT_##kind, false, (id)})
#define PT_WRITE(kind, id) ((struct plan_test_effect){PLAN_EFFECT_##kind, true, (id)})

#endif
