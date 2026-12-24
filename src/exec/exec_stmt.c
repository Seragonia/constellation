#include "exec_internal.h"
#include "pc.h"

/* A statement runs a stack of frames. Each frame runs one chain of operators to its end: the root frame into result
 * batches, and a sub-plan frame (pushed by exec_subplan_call) into its caller's spool. A frame is a runner at the start
 * of its own control slab, followed by the control blocks of its operators, its stage spools and the per-operator
 * counts, so the C stack never depends on nesting. */
enum : uint32_t {
    CTRL_RUNNER_BYTES = 3840,
    CTRL_OPS = CTRL_RUNNER_BYTES,
    CTRL_SPOOLS = CTRL_OPS + EXEC_CHAIN_MAX * EXEC_CTRL_BYTES,
    CTRL_STATS = CTRL_SPOOLS + (EXEC_STAGES_MAX - 1) * EXEC_SPOOL_BYTES,
    CTRL_FLUSH = CTRL_STATS + EXEC_CHAIN_MAX * 56, /* struct op_stats */
    STEPS_PER_TURN = 64,
    GRANT_FIXED = 5,    /* control 1, compile window 2, result credit 2 */
    FEED_MIN_SLABS = 2, /* the feed's state and its cursor's batch */
};

static_assert(GRANT_FIXED + EXEC_STAGE_OVERHEAD + EXEC_OP_MIN_MAX <= MEM_STATEMENT_MIN_SLABS);

struct op_stats {
    uint64_t rows_in, rows_out, turns, cpu_ns, io_wait_ns, temp_written, temp_read;
};
static_assert(sizeof(struct op_stats) == 56);

/* Under PROFILE, the counts of one operator of a sub-plan frame, summed over the runs of the frame. */
struct frame_stats {
    plan_ref node;
    uint32_t stage;
    uint32_t pad;
    struct op_stats counts;
};
static_assert(CTRL_FLUSH + sizeof(struct store_wstate) <= MEM_SLAB_BYTES);

enum switch_dir : uint8_t { SWITCH_NONE, SWITCH_DOWN, SWITCH_UP };
enum : uint32_t { STAGE_CHUNK = 16 }; /* batches a stage gives the next one before it stops inside its inputs */

struct stmt;

struct runner {
    struct exec_ctx *ctx;
    struct stmt *owner;
    mem_slab ctrl; /* the slab this runner starts */
    struct runner *parent;
    uint32_t depth;          /* the runners above, each with a control slab of the grant */
    struct exec_spool *arg;  /* the Argument source of a sub-plan, or nullptr */
    struct exec_spool *sink; /* where a sub-plan's rows go; nullptr for the root, whose rows are the result */
    mem_slab in;             /* the current stage's input batch, read from its spool */
    struct pc_array saved;
    struct pc_array in_cache, once;
    struct exec_regex_kept *regexes;
    /* an input per stage, outputs, two write slabs per operator and registrations */
    uint16_t offsets[3 * EXEC_CHAIN_MAX + EXEC_STAGES_MAX + 1];
    uint16_t n_saved;
    uint16_t saved_below[EXEC_STAGES_MAX]; /* the saved slabs of the stages above, which wait for their own turn */
    struct exec_chain chain;
    mem_slab out[EXEC_CHAIN_MAX];
    uint8_t full[EXEC_CHAIN_MAX];
    uint8_t finished[EXEC_CHAIN_MAX];
    uint8_t opened[EXEC_CHAIN_MAX];
    uint16_t extra[EXEC_CHAIN_MAX];         /* each operator's allowance, counted in the statement's extra_out */
    uint8_t upstream_done[EXEC_STAGES_MAX]; /* the stage above finished and sealed its spool */
    uint8_t spool_open[EXEC_STAGES_MAX];
    uint8_t input_eof[EXEC_STAGES_MAX];
    uint8_t in_saved[EXEC_STAGES_MAX]; /* the stage was left with its input batch among the saved slabs */
    uint32_t stage;
    uint32_t written; /* batches the stage gave the next one since it started */
    uint8_t in_full, result_ready, done, active, want, starting;
    uint8_t indexes; /* the statement registered indexes, flushed before it ends */
    uint8_t flushed;
    uint8_t calling; /* a sub-plan call is pending: call_plan, call_arg, call_out */
    uint8_t passing; /* the running push hands its input batch on: exec_pass */
    uint16_t stop;   /* 1 + the operator that needs no more input: exec_input_done */
    plan_ref call_plan;
    struct exec_spool *call_arg;
    struct exec_spool *call_out;
};
static_assert(sizeof(struct runner) <= CTRL_RUNNER_BYTES);

struct stmt {
    struct exec_ctx *ctx;
    struct runner *root;
    struct runner *top;
    uint32_t grant_slabs;
    bool outgrown;        /* the grant could not grow for a sub-plan frame */
    uint32_t extra_out;   /* slabs of the grant handed to operators as their allowance, until their frame closes */
    uint8_t writes;       /* a write runs: the end checks are due */
    uint8_t store_open;   /* store's statement state is open */
    uint8_t eval_waiting; /* eval_ws holds a call that returned CN_WAIT */
    uint64_t blank_next;  /* the next ephemeral blank node id, from EXEC_EPHEMERAL_ID_BASE */
    cn_status failed;
    struct held_index *first_index; /* the root control slab holds the first registration */
    mem_slab held;
    uint32_t n_held;
    bool deleted_open;
    struct exec_spool deleted; /* (graph, node) of each node deleted without DETACH */
    mem_slab check_ids;        /* the end check's batch of that list, then its iterator */
    mem_slab check_iter;
    bool yield;               /* an operator asked to be called again later: the turn ends */
    struct pc_array compiled; /* ctx->compiled while the statement is open */
    struct pc_array frames;   /* PROFILE: struct frame_stats of the sub-plan frames' operators, once one ended */
    uint32_t n_frame_ops;
    bool frames_open;
    mem_slab adj; /* the adjacency sets, exec_adj.c */
    mem_slab props;
    uint32_t prop_reads;
    bool props_full;
    struct store_wstate eval_ws;
    struct store_wstate commit_ws; /* the index flush of a commit point */
    struct parallel *team;
    uint32_t range, limit;
    bool tried;
    bool commit_flushed;
};
static_assert(sizeof(struct stmt) <= EXEC_STMT_BYTES);

static struct stmt *state(struct exec_stmt *handle)
{
    return (struct stmt *)(void *)handle->state;
}

struct pc_array *exec_in_cache(struct exec_stmt *stmt)
{
    return &state(stmt)->root->in_cache;
}

struct exec_regex_kept **exec_regexes(struct exec_stmt *stmt)
{
    struct runner *root = state(stmt)->root;
    return root == nullptr ? nullptr : &root->regexes;
}

struct pc_array *exec_once(struct exec_stmt *stmt)
{
    struct runner *root = state(stmt)->root;
    return root == nullptr ? nullptr : &root->once;
}

/* The stmt field of an operator names its runner, which only this file reads. */
static struct runner *runner_of(const exec_op *oper)
{
    return (struct runner *)(void *)oper->stmt;
}

static exec_op *op_at(struct runner *self, uint32_t idx)
{
    return (exec_op *)(void *)((uint8_t *)self->ctrl.ptr + CTRL_OPS + (size_t)idx * EXEC_CTRL_BYTES);
}

exec_op *exec_stmt_source(struct exec_stmt *stmt)
{
    return op_at(state(stmt)->root, 0);
}

/* The spool between stage s - 1 and stage s. */
static struct exec_spool *spool_at(struct runner *self, uint32_t stage)
{
    return (struct exec_spool *)(void *)((uint8_t *)self->ctrl.ptr + CTRL_SPOOLS +
                                         (size_t)(stage - 1) * EXEC_SPOOL_BYTES);
}

static struct op_stats *stats_at(struct runner *self, uint32_t idx)
{
    return (struct op_stats *)(void *)((uint8_t *)self->ctrl.ptr + CTRL_STATS) + idx;
}

static struct store_wstate *flush_state(struct runner *self)
{
    return (struct store_wstate *)(void *)((uint8_t *)self->ctrl.ptr + CTRL_FLUSH);
}

static cn_status index_flush(struct runner *self)
{
    return store_index_flush(self->ctx->txn, flush_state(self), self->ctx->wait, &self->ctx->run);
}

static struct exec_batch *batch_of(mem_slab slab)
{
    return slab.ptr;
}

static void stage_bounds(const struct runner *self, uint32_t stage, uint32_t *first, uint32_t *last)
{
    uint32_t i = 0;
    while (self->chain.stage[i] != stage) i++;
    *first = i;
    while (i + 1 < self->chain.n_ops && self->chain.stage[i + 1] == stage) i++;
    *last = i;
}

/* Operator services. */

struct exec_ctx *exec_op_ctx(exec_op *oper)
{
    return runner_of(oper)->ctx;
}

struct run_ctx *exec_ctx_run(struct exec_ctx *ctx)
{
    return &ctx->run;
}

mem_slab *exec_stmt_adj(struct exec_ctx *ctx)
{
    return &state(ctx->stmt)->adj;
}

enum : uint32_t {
    PROP_PAGES = MEM_SLAB_BYTES / sizeof(mem_slab),
    PROP_SLOTS = MEM_SLAB_BYTES / sizeof(struct exec_prop_slot)
};

/* A cache miss must never consume a slab promised to the pipeline. */
static bool prop_page(struct stmt *self, mem_slab *page)
{
    if (page->ptr != nullptr) return true;
    if (self->props_full) return false;
    struct run_ctx *run = &self->ctx->run;
    if (mem_grant_grow(run->runtime, run->account, 1)) {
        if (mem_slab_get(run->runtime, run->account, page) == CN_OK) {
            memset(page->ptr, 0, MEM_SLAB_BYTES);
            return true;
        }
        (void)mem_grant_shrink(run->runtime, run->account, 1);
    }
    self->props_full = true;
    return false;
}

struct exec_prop_slot *exec_stmt_prop_slot(struct exec_ctx *ctx, uint64_t node, uint64_t key)
{
    if (!ctx->read_only || ctx->stmt == nullptr) return nullptr;
    struct stmt *self = state(ctx->stmt);
    if (self->prop_reads < 64) {
        self->prop_reads++;
        return nullptr;
    }
    if (!prop_page(self, &self->props)) return nullptr;
    mem_slab *pages = self->props.ptr;
    mem_slab *page = &pages[node / PROP_SLOTS % PROP_PAGES];
    if (!prop_page(self, page)) return nullptr;
    struct exec_prop_slot *slots = page->ptr;
    return &slots[(node ^ key) % PROP_SLOTS];
}

struct exec_batch *exec_out(exec_op *oper)
{
    return batch_of(runner_of(oper)->out[oper->id]);
}

struct exec_spool *exec_op_arg(const exec_op *oper)
{
    return runner_of(oper)->arg;
}

cn_status exec_emit(exec_op *oper)
{
    struct runner *self = runner_of(oper);
    self->full[oper->id] = 1;
    stats_at(self, oper->id)->rows_out += batch_of(self->out[oper->id])->rows;
    return CN_PENDING;
}

cn_status exec_op_slab(exec_op *oper, mem_slab *out)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (oper->slabs_held >= oper->slabs_budget) return CN_ERR_INTERNAL;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, out));
    oper->slabs_held++;
    return CN_OK;
}

void exec_op_slab_put(exec_op *oper, mem_slab slab)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_ASSERT(oper->slabs_held > 0);
    oper->slabs_held--;
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
}

bool exec_op_grow(exec_op *oper, uint32_t extra_slabs)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (extra_slabs > UINT16_MAX - oper->slabs_budget ||
        !mem_grant_grow(ctx->run.runtime, ctx->run.account, extra_slabs))
        return false;
    oper->slabs_budget = (uint16_t)(oper->slabs_budget + extra_slabs);
    return true;
}

cn_status exec_subplan_call(exec_op *oper, uint32_t child, struct exec_spool *arg, struct exec_spool *out)
{
    struct runner *self = runner_of(oper);
    struct plan_node node;
    CN_TRY(exec_node_get(self->ctx, oper->node, &node));
    if (child >= node.child_count || out == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(plan_list_get(self->ctx->arena, node.children, child, &self->call_plan));
    self->call_arg = arg;
    self->call_out = out;
    self->calling = 1;
    return CN_CALL;
}

/* The feed: the source of a chain that was cut from a longer one (exec_chain_plan). It runs the rest of the chain,
 * rooted at its node, as a sub-plan into a spool, with the Argument of the frame, and then gives its rows. */
struct feed_state {
    struct exec_spool spool;
    struct exec_cursor cur;
    mem_slab batch; /* the cursor's batch */
    uint8_t called, calling, parked;
};
static_assert(sizeof(struct feed_state) <= MEM_SLAB_BYTES);

static struct feed_state *feed_of(exec_op *oper)
{
    return ((mem_slab *)(void *)oper->priv)->ptr;
}

static cn_status feed_open(exec_op *oper, struct exec_ctx *)
{
    mem_slab *priv = (mem_slab *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, priv));
    struct feed_state *state = priv->ptr;
    memset(state, 0, sizeof *state);
    CN_TRY(exec_op_slab(oper, &state->batch));
    state->cur.batch = state->batch.ptr;
    return CN_OK;
}

static cn_status feed_finish(exec_op *oper)
{
    struct feed_state *state = feed_of(oper);
    struct runner *self = runner_of(oper);
    struct exec_ctx *ctx = self->ctx;
    state->calling = 0;
    if (!state->called) {
        CN_TRY(exec_spool_open(&state->spool, ctx, TMP_REWINDABLE));
        state->called = 1;
        state->cur.spool = &state->spool;
        if (self->arg != nullptr) CN_TRY(exec_spool_rewind(self->arg));
        state->calling = 1;
        self->call_plan = oper->node;
        self->call_arg = self->arg;
        self->call_out = &state->spool;
        self->calling = 1;
        return CN_CALL;
    }
    for (;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&state->cur, &row);
        if (status == CN_EOF) return CN_EOF;
        CN_TRY(status);
        struct exec_batch *out = exec_out(oper);
        CN_TRY(exec_row_begin_or_emit(oper, out));
        status = exec_copy_cells(ctx, state->cur.batch, row, out, 0);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
        exec_cursor_next(&state->cur);
    }
}

/* When parked, the feed keeps its state slab and its spool, which its sub-plan may be writing; the cursor reads the
 * spool again up to its row. */
static cn_status feed_park(exec_op *oper)
{
    struct feed_state *state = feed_of(oper);
    if (state->parked) return CN_OK;
    if (state->called && !state->calling) exec_spool_park(&state->spool);
    state->cur.stale = state->cur.stale || state->cur.loaded;
    exec_op_slab_put(oper, state->batch);
    state->batch = (mem_slab){0};
    state->cur.batch = nullptr;
    state->parked = 1;
    return CN_OK;
}

static cn_status feed_unpark(exec_op *oper)
{
    struct feed_state *state = feed_of(oper);
    if (!state->parked) return CN_OK;
    CN_TRY(exec_op_slab(oper, &state->batch));
    state->cur.batch = state->batch.ptr;
    state->parked = 0;
    return CN_OK;
}

static void feed_close(exec_op *oper)
{
    mem_slab *priv = (mem_slab *)(void *)oper->priv;
    struct feed_state *state = priv->ptr;
    if (state == nullptr) return;
    if (state->called) exec_spool_close(&state->spool);
    if (state->batch.ptr != nullptr) exec_op_slab_put(oper, state->batch);
    exec_op_slab_put(oper, *priv);
    *priv = (mem_slab){0};
}

static cn_status feed_push(exec_op *, struct exec_batch *)
{
    return CN_ERR_INTERNAL;
}

static const exec_vtab feed_vtab = {feed_open, feed_push, feed_finish, feed_park, feed_unpark, feed_close};

/* Stage planning. */

/* A Project or PathSearch with children beyond its input holds inline sub-plans (exec_inline_open). */
static bool holds_inline(const struct plan_node *node)
{
    return node->child_count > 1 && (node->op == PLAN_OP_PROJECT || node->op == PLAN_OP_PATH_SEARCH);
}

/* The registry entry of the procedure a ProcedureCall runs, or nullptr. */
static const struct func_entry *call_entry(struct plan_arena *arena, const struct exec_funcs *funcs,
                                           const struct plan_node *node)
{
    struct plan_procedure_call call;
    if (node->op != PLAN_OP_PROCEDURE_CALL || funcs == nullptr ||
        plan_arena_read(arena, node->params, &call, sizeof call) != CN_OK)
        return nullptr;
    return exec_func_get(funcs, call.func);
}

static uint32_t op_min(struct plan_arena *arena, const struct exec_funcs *funcs, const struct plan_node *node)
{
    const struct exec_op_decl *decl = exec_op_decl_get(node->op);
    const struct func_entry *procedure = call_entry(arena, funcs, node);
    uint32_t min = decl != nullptr ? decl->min_slabs : EXEC_OP_MIN_MAX;
    if (procedure != nullptr && procedure->min_slabs != 0) min = procedure->min_slabs;
    struct plan_physical *phys = nullptr;
    if (node->physical != 0 && plan_arena_pin(arena, node->physical, (void **)&phys) == CN_OK) {
        if (phys->min_slabs != 0) min = phys->min_slabs;
        plan_arena_unpin(arena, node->physical);
    }
    return holds_inline(node) ? min + EXEC_INLINE_SLABS : min;
}

/* Whether the chain continues through child 0. An operator that drives sub-plans reads its other children through them,
 * and Join and the set operators read every child that way. */
static bool chain_continues(const struct plan_node *node, const struct exec_op_decl *decl)
{
    if (node->child_count == 0) return false;
    if ((decl->flags & EXEC_OP_SUBPLANS) == 0) return node->child_count == 1 || holds_inline(node);
    return node->op == PLAN_OP_APPLY || node->op == PLAN_OP_REPEAT || node->op == PLAN_OP_HASH_JOIN;
}

/* Assigns stages greedily from the source: a stage takes operators as long as their minimums, one slab per inner
 * boundary and the stage overhead fit the execution part of the grant. *overflow is the place in down where stage
 * EXEC_STAGES_MAX would begin, or UINT32_MAX when the chain fits. */
static cn_status stages_assign(const plan_ref *down, const uint32_t *mins, const uint32_t *parks, const bool *holds,
                               const bool *cut_below, uint32_t n, uint32_t budget, struct exec_chain *out,
                               uint32_t *overflow)
{
    uint32_t stage = 0;
    uint32_t cost = EXEC_STAGE_OVERHEAD;
    bool held = false; /* an operator of the current stage keeps its state while it gives output */
    *overflow = UINT32_MAX;
    memset(out->whole, 0, sizeof out->whole);
    memset(out->eager, 0, sizeof out->eager);
    out->peak = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t down_i = n - 1 - i;
        out->node[i] = down[down_i];
        uint32_t add = mins[down_i] + (cost > EXEC_STAGE_OVERHEAD ? 1 : 0);
        bool eager = i > 0 && cut_below[down_i];
        if (cost > EXEC_STAGE_OVERHEAD && (eager || cost + add > budget)) {
            if (++stage == EXEC_STAGES_MAX) {
                *overflow = down_i;
                return CN_OK;
            }
            cost = EXEC_STAGE_OVERHEAD;
            add = mins[down_i];
            out->whole[stage] = eager || held;
            out->eager[stage] = eager;
            held = false;
        }
        if (cost + add > budget) return CN_ERR_MEMORY_LIMIT;
        cost += add;
        if (cost > out->peak) out->peak = cost;
        out->stage[i] = (uint8_t)stage;
        held = held || holds[down_i];
        if (!parks[down_i] && stage > 0) out->whole[stage] = 1;
    }
    out->n_ops = n;
    out->n_stages = stage + 1;
    return CN_OK;
}

/* A chain of operators from root, cut into stages. A chain of more than EXEC_CHAIN_MAX operators or EXEC_STAGES_MAX
 * stages keeps its top part, and a feed at its source runs the rest as a sub-plan, which is cut again in the same
 * way. */
cn_status exec_chain_plan(struct plan_arena *arena, const struct exec_funcs *funcs, plan_ref root, uint32_t grant_slabs,
                          struct exec_chain *out)
{
    memset(out, 0, sizeof *out);
    plan_ref down[EXEC_CHAIN_MAX];
    uint32_t mins[EXEC_CHAIN_MAX];
    uint32_t parks[EXEC_CHAIN_MAX];
    bool holds[EXEC_CHAIN_MAX];
    bool cut_below[EXEC_CHAIN_MAX] = {0};
    uint32_t n = 0, above = 0;
    bool scan = false;
    for (plan_ref ref = root; ref != 0;) {
        if (n == EXEC_CHAIN_MAX - 1) {
            scan = false;
            down[n] = ref;
            n++;
            out->feed = 1;
            break;
        }
        struct plan_node *node = nullptr;
        CN_TRY(plan_node_pin(arena, ref, &node));
        struct plan_node copy = *node;
        plan_node_unpin(arena, ref);
        /* An Eager is a full cut between stages, not an operator. On top of a chain it needs no cut, because the reader
         * of the chain starts after the chain ends. */
        if (copy.op == PLAN_OP_EAGER || copy.op == PLAN_OP_BARRIER) {
            if (n > 0) cut_below[n - 1] = true;
            CN_TRY(plan_list_get(arena, copy.children, 0, &ref));
            continue;
        }
        const struct exec_op_decl *decl = exec_op_decl_get(copy.op);
        if (decl == nullptr) return CN_ERR_INTERNAL;
        if ((decl->flags & EXEC_OP_SUBPLANS) == 0 && copy.child_count > 1 && !holds_inline(&copy))
            return CN_ERR_UNSUPPORTED;
        down[n] = ref;
        mins[n] = op_min(arena, funcs, &copy);
        parks[n] = decl->flags & EXEC_OP_PARK_INPUT;
        holds[n] = (decl->flags & EXEC_OP_HOLDS) != 0;
        scan = copy.op == PLAN_OP_SCAN;
        if (n > 0) above += mins[n - 1] + 1;
        n++;
        ref = 0;
        if (chain_continues(&copy, decl)) CN_TRY(plan_list_get(arena, copy.children, 0, &ref));
    }
    const uint32_t budget = grant_slabs > GRANT_FIXED ? grant_slabs - GRANT_FIXED : 0;
    if (scan && mins[n - 1] > EXEC_OP_MIN_MAX && EXEC_STAGE_OVERHEAD + mins[n - 1] > budget) {
        // No stage holds a cursor for each property: the Scan takes what the operators above leave in one stage.
        const uint32_t used = EXEC_STAGE_OVERHEAD + above;
        mins[n - 1] = budget > used + EXEC_OP_MIN_MAX ? budget - used : EXEC_OP_MIN_MAX;
        out->scan_min = mins[n - 1];
    }
    for (;;) {
        if (out->feed) {
            mins[n - 1] = FEED_MIN_SLABS;
            parks[n - 1] = 1;
            holds[n - 1] = false;
        }
        uint32_t overflow = 0;
        CN_TRY(stages_assign(down, mins, parks, holds, cut_below, n, budget, out, &overflow));
        if (overflow == UINT32_MAX) return CN_OK;
        n = overflow + 1;
        out->feed = 1;
    }
}

cn_status exec_stage_plan(struct plan_arena *arena, const struct exec_funcs *funcs, plan_ref physical_root,
                          uint32_t grant_slabs, plan_ref *stage_list)
{
    struct exec_chain chain;
    *stage_list = 0;
    CN_TRY(exec_chain_plan(arena, funcs, physical_root, grant_slabs, &chain));
    // The node of a feed is the root of the sub-plan that it runs, whose operators have no stage in this chain.
    for (uint32_t i = 0; i + chain.feed < chain.n_ops; i++)
        CN_TRY(plan_list_append(arena, stage_list, chain.stage[chain.n_ops - 1 - i]));
    return CN_OK;
}

/* Running. */

/* The minimum slabs of the chain's operator idx, and whether it takes a share of the grant. */
static uint32_t chain_min(const struct runner *self, uint32_t idx, const struct plan_node *node, bool *grows)
{
    const struct exec_op_decl *decl = exec_op_decl_get(node->op);
    const struct func_entry *procedure = call_entry(self->ctx->arena, self->ctx->funcs, node);
    const bool feed = idx == 0 && self->chain.feed;
    *grows = !feed && ((decl != nullptr && (decl->flags & EXEC_OP_GROWS) != 0) ||
                       (procedure != nullptr && (procedure->flags & FUNC_GROWS) != 0));
    if (idx == 0 && !feed && self->chain.scan_min != 0) return self->chain.scan_min;
    return feed ? FEED_MIN_SLABS : op_min(self->ctx->arena, self->ctx->funcs, node);
}

static cn_status out_take(struct runner *self, uint32_t idx)
{
    struct exec_col_def defs[EXEC_COLS_MAX];
    uint32_t n = 0;
    struct exec_ctx *ctx = self->ctx;
    CN_TRY(exec_out_defs(ctx, self->chain.node[idx], defs, &n));
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &self->out[idx]));
    const uint64_t start = self->ctx->identity_start;
    cn_status status = exec_batch_init(batch_of(self->out[idx]), defs, n, start, start);
    if (status != CN_OK) {
        mem_slab_put(ctx->run.runtime, ctx->run.account, self->out[idx]);
        self->out[idx] = (mem_slab){0};
    }
    return status;
}

static void out_put(struct runner *self, uint32_t idx)
{
    if (self->out[idx].ptr == nullptr) return;
    exec_batch_unref(self->ctx->lobs, batch_of(self->out[idx]));
    mem_slab_put(self->ctx->run.runtime, self->ctx->run.account, self->out[idx]);
    self->out[idx] = (mem_slab){0};
    self->full[idx] = 0;
}

static cn_status op_start(struct runner *self, uint32_t idx)
{
    exec_op *oper = op_at(self, idx);
    if (self->opened[idx]) return oper->vt->unpark(oper);
    struct plan_node node;
    CN_TRY(exec_node_get(self->ctx, self->chain.node[idx], &node));
    const exec_vtab *vtab = idx == 0 && self->chain.feed ? &feed_vtab : exec_op_vtab(node.op);
    if (vtab == nullptr)
        return base_error_set(self->ctx->run.error, CN_ERR_UNSUPPORTED, 0, "operator not run by this version");
    memset(oper, 0, sizeof *oper);
    *oper = (exec_op){.vt = vtab,
                      .stmt = (struct exec_stmt *)(void *)self,
                      .node = self->chain.node[idx],
                      .id = idx,
                      .kind = node.op};
    bool grows = false;
    oper->slabs_budget = (uint16_t)chain_min(self, idx, &node, &grows);
    oper->slabs_extra = self->extra[idx];
    cn_status status = vtab->open(oper, self->ctx);
    if (status == CN_OK)
        self->opened[idx] = 1;
    else
        vtab->close(oper);
    return status;
}

/* Rule 5: the grant left after the fixed part, the control slabs of the frames, the minimums of this stage and the
 * allowances already given out is shared equally by the operators of the stage that grow and are not open yet; the
 * first ones take the remainder. An allowance is not a reservation: the grant can be asked back, so its holder spills
 * when a slab is refused. */
static cn_status stage_shares(struct runner *self, uint32_t first, uint32_t last)
{
    uint32_t cost = GRANT_FIXED + EXEC_STAGE_OVERHEAD + (last - first) + self->depth;
    uint32_t n_grow = 0;
    for (uint32_t i = first; i <= last; i++) {
        if (self->finished[i]) continue;
        struct plan_node node;
        CN_TRY(exec_node_get(self->ctx, self->chain.node[i], &node));
        bool grows = false;
        cost += chain_min(self, i, &node, &grows);
        if (!self->opened[i] && grows) n_grow++;
    }
    cost += self->owner->extra_out;
    if (n_grow == 0 || self->owner->grant_slabs <= cost) return CN_OK;
    const uint32_t spare = self->owner->grant_slabs - cost;
    uint32_t nth = 0;
    for (uint32_t i = first; i <= last; i++) {
        if (self->finished[i]) continue;
        struct plan_node node;
        CN_TRY(exec_node_get(self->ctx, self->chain.node[i], &node));
        bool grows = false;
        (void)chain_min(self, i, &node, &grows);
        if (self->opened[i] || !grows) continue;
        uint32_t share = spare / n_grow + (nth++ < spare % n_grow ? 1u : 0u);
        if (share > UINT16_MAX) share = UINT16_MAX;
        self->extra[i] = (uint16_t)share;
        self->owner->extra_out += share;
    }
    return CN_OK;
}

/* Save only self-contained slabs. Close can then discard the image even if a read failed on resume. */
enum : uint32_t { IMAGE_PARTS = MEM_SLAB_BYTES / PC_ELEM_MAX };

static cn_status save_slab(struct runner *self, mem_slab *slot)
{
    if (slot->ptr == nullptr) return CN_OK;
    struct run_ctx *run = &self->ctx->run;
    if (self->n_saved == 0) CN_TRY(pc_array_open(&self->saved, run, PC_ELEM_MAX, 0));
    cn_status status = pc_array_write_run(&self->saved, self->n_saved * IMAGE_PARTS, IMAGE_PARTS, slot->ptr);
    if (status != CN_OK) {
        if (self->n_saved == 0) pc_array_close(&self->saved);
        return status;
    }
    self->offsets[self->n_saved++] =
        slot == &self->owner->held ? UINT16_MAX : (uint16_t)((uint8_t *)slot - (uint8_t *)self);
    mem_slab_put(run->runtime, run->account, *slot);
    *slot = (mem_slab){0};
    return CN_OK;
}

cn_status exec_save_slab(exec_op *oper, mem_slab *slot)
{
    return save_slab(runner_of(oper), slot);
}

/* Saves the parked stage's batches that hold rows, except the result the host has not taken yet. */
static cn_status batches_save(struct runner *self)
{
    if (self->in_full && !exec_batch_has_lobs(self->in.ptr)) CN_TRY(save_slab(self, &self->in));
    for (uint32_t i = 0; i < self->chain.n_ops; i++)
        if (self->out[i].ptr != nullptr && !(self->result_ready && i + 1 == self->chain.n_ops) &&
            !exec_batch_has_lobs(self->out[i].ptr))
            CN_TRY(save_slab(self, &self->out[i]));
    return CN_OK;
}

static cn_status resume_indexes(struct stmt *owner, mem_slab slab);

static cn_status resume_slabs(struct runner *self)
{
    struct run_ctx *run = &self->ctx->run;
    while (self->n_saved > self->saved_below[self->stage]) {
        uint32_t i = self->n_saved - 1u;
        mem_slab slab;
        CN_TRY(mem_slab_get(run->runtime, run->account, &slab));
        cn_status status = pc_array_read_run(&self->saved, i * IMAGE_PARTS, IMAGE_PARTS, slab.ptr);
        if (status != CN_OK) {
            mem_slab_put(run->runtime, run->account, slab);
            return status;
        }
        if (self->offsets[i] == UINT16_MAX) {
            CN_TRY(resume_indexes(self->owner, slab));
        } else {
            *(mem_slab *)(void *)((uint8_t *)self + self->offsets[i]) = slab;
        }
        if (--self->n_saved == 0) pc_array_close(&self->saved);
    }
    return CN_OK;
}

static cn_status stage_start(struct runner *self)
{
    CN_TRY(resume_slabs(self));
    if (self->in_saved[self->stage]) self->in_full = 1;
    self->in_saved[self->stage] = 0;
    uint32_t first = 0;
    uint32_t last = 0;
    stage_bounds(self, self->stage, &first, &last);
    if (!self->starting) {
        CN_TRY(stage_shares(self, first, last));
        self->starting = (uint8_t)(first + 1);
    }
    if (self->stage > 0 && self->in.ptr == nullptr)
        CN_TRY(mem_slab_get(self->ctx->run.runtime, self->ctx->run.account, &self->in));
    // A retry resumes at the interrupted open or unpark. No push may run before the last one succeeds.
    for (uint32_t i = self->starting - 1u; i <= last; i++) {
        if (self->out[i].ptr == nullptr) CN_TRY(out_take(self, i));
        if (!self->finished[i]) CN_TRY(op_start(self, i));
        self->starting++;
    }
    self->starting = 0;
    self->active = 1;
    return CN_OK;
}

/* Parks the current stage's operators, closes the finished ones and gives back its empty batches. A batch with rows
 * stays, which only happens when a sub-plan call parks the stage mid-stream. */
static cn_status stage_park(struct runner *self)
{
    uint32_t first = 0;
    uint32_t last = 0;
    stage_bounds(self, self->stage, &first, &last);
    cn_status status = CN_OK;
    for (uint32_t i = first; i <= last; i++) {
        exec_op *oper = op_at(self, i);
        if (self->opened[i] && self->finished[i]) {
            oper->vt->close(oper);
            self->opened[i] = 0;
        } else if (self->opened[i] && status == CN_OK) {
            status = oper->vt->park(oper);
        }
        if (self->out[i].ptr != nullptr && !self->full[i] && batch_of(self->out[i])->rows == 0) out_put(self, i);
    }
    if (self->in.ptr != nullptr && !self->in_full) {
        mem_slab_put(self->ctx->run.runtime, self->ctx->run.account, self->in);
        self->in = (mem_slab){0};
    }
    if (self->stage > 0 && self->spool_open[self->stage]) exec_spool_park(spool_at(self, self->stage));
    self->active = 0;
    return status;
}

static cn_status spool_ensure(struct runner *self, uint32_t stage)
{
    if (self->spool_open[stage]) return CN_OK;
    CN_TRY(exec_spool_open(spool_at(self, stage), self->ctx, TMP_FORWARD));
    exec_spool_hold(spool_at(self, stage));
    self->spool_open[stage] = 1;
    return CN_OK;
}

static bool input_full(const struct runner *self, uint32_t first, uint32_t jdx)
{
    return jdx == first ? self->in_full != 0 : self->full[jdx - 1] != 0;
}

static bool input_ended(const struct runner *self, uint32_t first, uint32_t jdx)
{
    if (jdx == first) return self->stage == 0 || self->input_eof[self->stage];
    return self->finished[jdx - 1] && !self->full[jdx - 1];
}

static void consume(struct runner *self, uint32_t first, uint32_t jdx, struct exec_batch *batch)
{
    stats_at(self, jdx)->rows_in += exec_live_count(batch);
    uint64_t next_batch = batch->batch + 1;
    if (self->passing) {
        /* the input's slab becomes the operator's full output, and its empty output becomes the input slot */
        mem_slab *input = jdx == first ? &self->in : &self->out[jdx - 1];
        const mem_slab empty = self->out[jdx];
        stats_at(self, jdx)->rows_out += exec_live_count(batch);
        self->out[jdx] = *input;
        *input = empty;
        batch = batch_of(empty);
        self->full[jdx] = 1;
        self->passing = 0;
    } else {
        exec_batch_unref(self->ctx->lobs, batch);
        exec_batch_clear(batch);
    }
    batch->batch = next_batch;
    if (jdx == first)
        self->in_full = 0;
    else
        self->full[jdx - 1] = 0;
}

bool exec_pass_ok(exec_op *oper, const struct exec_batch *input)
{
    const struct runner *self = runner_of(oper);
    uint32_t first = 0;
    uint32_t last = 0;
    stage_bounds(self, self->stage, &first, &last);
    const struct exec_batch *out = batch_of(self->out[oper->id]);
    return oper->id != last && !self->full[oper->id] && out->rows == 0 && exec_batch_same_layout(input, out);
}

void exec_pass(exec_op *oper)
{
    runner_of(oper)->passing = 1;
}

void exec_input_done(exec_op *oper)
{
    struct runner *self = runner_of(oper);
    /* A write below runs to completion. */
    if (self->ctx->read_only) self->stop = (uint16_t)(oper->id + 1u);
}

static void batch_drop(struct runner *self, mem_slab slab)
{
    exec_batch_unref(self->ctx->lobs, batch_of(slab));
    exec_batch_clear(batch_of(slab));
}

/* Ends the inputs of the operator that asked for it: the operators before it in the stage give nothing more, and the
 * stage reads no more of its spool, so the stages above are not run again. They close with the statement. */
static void input_stop(struct runner *self, uint32_t first)
{
    const uint32_t at = self->stop - 1u;
    self->stop = 0;
    for (uint32_t j = first; j < at; j++) {
        batch_drop(self, self->out[j]);
        self->full[j] = 0;
        self->finished[j] = 1;
    }
    if (self->in_full) batch_drop(self, self->in);
    self->in_full = 0;
    self->input_eof[self->stage] = 1;
    if (self->want == SWITCH_UP) self->want = SWITCH_NONE;
}

cn_status exec_node_write_only(exec_op *oper, bool *eligible)
{
    const struct runner *self = runner_of(oper);
    const struct exec_chain *chain = &self->chain;
    *eligible = false;
    if (self->parent || chain->feed || !oper->id || oper->id + 2 != chain->n_ops) return CN_OK;
    struct plan_node node;
    CN_TRY(exec_node_get(self->ctx, chain->node[oper->id + 1], &node));
    if (node.op != PLAN_OP_RESULT) return CN_OK;
    struct plan_result result;
    CN_TRY(exec_object_get(self->ctx, node.params, &result, sizeof result));
    uint64_t n = 0;
    if (result.columns) CN_TRY(plan_list_count(self->ctx->arena, result.columns, &n));
    if (n || result.empty_rows || result.bulk) return CN_OK;
    for (uint32_t i = 1; i < oper->id; i++) {
        CN_TRY(exec_node_get(self->ctx, chain->node[i], &node));
        if (node.op != PLAN_OP_FILTER) return CN_OK;
    }
    CN_TRY(exec_node_get(self->ctx, chain->node[0], &node));
    if (node.op == PLAN_OP_SEEK) {
        struct plan_seek seek;
        CN_TRY(exec_object_get(self->ctx, node.params, &seek, sizeof seek));
        *eligible = !seek.out_col;
        return CN_OK;
    }
    if (node.op != PLAN_OP_SCAN) return CN_OK;
    struct plan_scan scan;
    CN_TRY(exec_object_get(self->ctx, node.params, &scan, sizeof scan));
    *eligible = scan.element == PLAN_ELEMENT_NODE && !scan.out_col && !scan.count;
    return CN_OK;
}

bool exec_op_ends_stage(exec_op *oper)
{
    const struct runner *self = runner_of(oper);
    uint32_t first = 0;
    uint32_t last = 0;
    stage_bounds(self, self->stage, &first, &last);
    return oper->id == last;
}

exec_op *exec_consumer(exec_op *oper)
{
    struct runner *self = runner_of(oper);
    uint32_t next = oper->id + 1;
    if (next == self->chain.n_ops || self->chain.stage[next] != self->stage) return nullptr;
    return op_at(self, next);
}

bool exec_single_stage(exec_op *oper)
{
    const struct runner *self = runner_of(oper);
    return !self->parent && self->chain.n_stages == 1 && !self->chain.feed;
}

/* One call of operator j: push when its input is full, otherwise finish. CN_CALL passes up with nothing consumed, and
 * the same call is made again once the sub-plan has run. */
static cn_status run_op(struct runner *self, uint32_t first, uint32_t jdx, bool push)
{
    exec_op *oper = op_at(self, jdx);
    struct exec_batch *batch = push ? batch_of(jdx == first ? self->in : self->out[jdx - 1]) : nullptr;
    stats_at(self, jdx)->turns++;
    // Timed only under PROFILE: the time of the call, the part of it during which its turn waited for I/O, and the temp
    // bytes that the call moved, all from the statement's counters, which the turn charges.
    const bool timed = self->ctx->profile != 0;
    struct base_obs *obs = nullptr;
    uint64_t began = 0, parked = 0, parked_after = 0, written = 0, read = 0;
    uint32_t requests = 0;
    if (timed) {
        obs = base_obs_now;
        sch_turn_waits(self->ctx->sch, &parked, &requests);
        began = os_now_monotonic_ns();
        if (obs != nullptr) {
            written = atomic_load_explicit(&obs->n[BASE_OBS_TEMP_WRITTEN], memory_order_relaxed);
            read = atomic_load_explicit(&obs->n[BASE_OBS_TEMP_READ], memory_order_relaxed);
        }
    }
    if (push) CN_ASSERT(exec_batch_flat(batch));
    cn_status status = push                          ? oper->vt->push(oper, batch)
                       : oper->vt->finish != nullptr ? oper->vt->finish(oper)
                                                     : CN_EOF;
    if (timed) {
        struct op_stats *counts = stats_at(self, jdx);
        counts->cpu_ns += os_now_monotonic_ns() - began;
        sch_turn_waits(self->ctx->sch, &parked_after, &requests);
        counts->io_wait_ns += parked_after - parked;
        if (obs != nullptr) {
            counts->temp_written +=
                atomic_load_explicit(&obs->n[BASE_OBS_TEMP_WRITTEN], memory_order_relaxed) - written;
            counts->temp_read += atomic_load_explicit(&obs->n[BASE_OBS_TEMP_READ], memory_order_relaxed) - read;
        }
    }
    plan_arena_unpin_all(self->ctx->arena);
    CN_ASSERT(buf_pins_held(self->ctx->run.pool) == 0);
    switch (status) {
    case CN_OK:
        if (push) consume(self, first, jdx, batch);
        return CN_OK;
    case CN_EOF:
        if (push) return CN_ERR_INTERNAL;
        self->finished[jdx] = 1;
        if (batch_of(self->out[jdx])->rows > 0) (void)exec_emit(oper);
        return CN_OK;
    case CN_PENDING:
        /* without a full output, PENDING means that a long step yields; it is called again in the same way next turn */
        if (!self->full[jdx]) self->owner->yield = true;
        return CN_OK;
    case CN_CALL: return self->calling ? CN_CALL : CN_ERR_INTERNAL;
    case CN_ERR_NO_FRAME: return status; /* drop pins and retry next turn */
    default: return status;
    }
}

/* Moves a full last batch on: to a result batch, the sub-plan's spool, or the spool of the next stage. */
static cn_status deliver(struct runner *self, uint32_t last)
{
    struct exec_batch *dest = batch_of(self->out[last]);
    if (self->stage + 1 == self->chain.n_stages) {
        if (self->sink == nullptr) {
            self->result_ready = 1;
            return CN_PENDING;
        }
        CN_TRY(exec_spool_write(self->sink, dest));
        exec_batch_clear(dest); /* its references moved into the spool */
        self->full[last] = 0;
        return CN_OK;
    }
    uint32_t next = self->stage + 1;
    CN_TRY(spool_ensure(self, next));
    CN_TRY(exec_spool_write(spool_at(self, next), dest));
    exec_batch_clear(dest);
    self->full[last] = 0;
    self->written++;
    if (!self->chain.whole[next] && (self->want == SWITCH_NONE || self->written >= STAGE_CHUNK))
        self->want = SWITCH_DOWN;
    return CN_OK;
}

/* Whether the stage gave the next one a chunk and can stop inside its inputs: a batch with large values is not saved,
 * so it is drained first. */
static bool chunk_done(const struct runner *self, uint32_t first, uint32_t last)
{
    if (self->want != SWITCH_DOWN || self->written < STAGE_CHUNK) return false;
    if (self->in_full && exec_batch_has_lobs(self->in.ptr)) return false;
    for (uint32_t i = first; i <= last; i++)
        if (exec_batch_has_lobs(self->out[i].ptr)) return false;
    return true;
}

/* Flushes what the stage holds before a switch: pushes full inputs, then hands partial batches on. */
static bool drain_step(struct runner *self, uint32_t first, uint32_t last, cn_status *status)
{
    for (uint32_t j = last + 1; j-- > first;)
        if (input_full(self, first, j)) {
            *status = run_op(self, first, j, true);
            return true;
        }
    for (uint32_t j = first; j <= last; j++)
        if (!self->full[j] && batch_of(self->out[j])->rows > 0) {
            (void)exec_emit(op_at(self, j));
            *status = CN_OK;
            return true;
        }
    return false;
}

static cn_status switch_stage(struct runner *self, uint32_t dest)
{
    if (self->spool_open[self->stage + 1] && dest > self->stage)
        CN_TRY(exec_spool_seal(spool_at(self, self->stage + 1)));
    CN_TRY(stage_park(self));
    if (dest > self->stage) {
        CN_TRY(batches_save(self));
        self->in_saved[self->stage] = self->in_full;
        self->in_full = 0;
        self->saved_below[dest] = self->n_saved;
    }
    self->stage = dest;
    self->written = 0;
    self->want = SWITCH_NONE;
    return stage_start(self);
}

static void close_stage_ops(struct runner *self, uint32_t stage)
{
    uint32_t first = 0;
    uint32_t last = 0;
    stage_bounds(self, stage, &first, &last);
    for (uint32_t i = first; i <= last; i++) {
        if (self->opened[i]) op_at(self, i)->vt->close(op_at(self, i));
        self->opened[i] = 0;
    }
}

cn_status exec_deleted_add(const exec_op *oper, const struct exec_batch *ids)
{
    struct stmt *owner = runner_of(oper)->owner;
    if (!owner->deleted_open) CN_TRY(exec_spool_open(&owner->deleted, owner->ctx, TMP_FORWARD));
    owner->deleted_open = true;
    CN_TRY(exec_spool_write(&owner->deleted, ids));
    return exec_spool_seal(&owner->deleted);
}

static void check_end(struct stmt *owner)
{
    struct run_ctx *run = &owner->ctx->run;
    if (owner->deleted_open) exec_spool_close(&owner->deleted);
    owner->deleted_open = false;
    if (owner->check_ids.ptr != nullptr) mem_slab_put(run->runtime, run->account, owner->check_ids);
    if (owner->check_iter.ptr != nullptr) mem_slab_put(run->runtime, run->account, owner->check_iter);
    owner->check_ids = owner->check_iter = (mem_slab){0};
}

static cn_status has_rels(struct stmt *owner, uint64_t graph, uint64_t node, bool *found)
{
    struct exec_ctx *ctx = owner->ctx;
    struct store_iter *iter = owner->check_iter.ptr;
    static_assert(sizeof(struct store_iter) <= MEM_SLAB_BYTES);
    *found = false;
    for (uint32_t dir = 0; dir < 2 && !*found; dir++) {
        uint16_t tag = dir == 0 ? FMT_KS_OUT : FMT_KS_IN;
        uint8_t low[EXEC_KEY_HEAD + 8];
        uint8_t high[EXEC_KEY_HEAD + 8];
        uint32_t len = exec_key_make(low, tag, graph, &node, 1);
        uint32_t high_len = exec_key_after_prefix(low, len, high);
        CN_TRY(store_iter_open(iter, ctx->txn, &ctx->run, tag, graph, 0, (cn_slice){low, len},
                               (cn_slice){high, high_len}, nullptr));
        const struct store_rows *rows = nullptr;
        cn_status status = store_iter_next_rows(iter, &rows);
        *found = status == CN_OK && rows->n > 0; // the close frees rows
        store_iter_close(iter);
        if (status != CN_EOF) CN_TRY(status);
    }
    return CN_OK;
}

/* The end-of-statement checks of 07-mvcc.md, with one batch of the deleted-node list per call: first that no node
 * deleted without DETACH keeps a visible relationship (D-DELETE-CHECK), then the constraints deferred to the end
 * (D-FK-END). */
static cn_status end_checks(struct stmt *owner, bool *done)
{
    struct exec_ctx *ctx = owner->ctx;
    *done = false;
    if (owner->deleted_open) {
        if (owner->check_ids.ptr == nullptr)
            CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &owner->check_ids));
        if (owner->check_iter.ptr == nullptr)
            CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &owner->check_iter));
        struct exec_batch *ids = owner->check_ids.ptr;
        cn_status status = exec_spool_read(&owner->deleted, ids);
        if (status != CN_EOF) {
            CN_TRY(status);
            for (uint32_t row = 0; row < ids->rows; row++) {
                val_ref graph;
                val_ref node;
                bool found = false;
                exec_cell_get(ids, 0, row, &graph);
                exec_cell_get(ids, 1, row, &node);
                CN_TRY(has_rels(owner, (uint64_t)graph.u.i, (uint64_t)node.u.i, &found));
                if (found) return exec_error(ctx, CN_ERR_CONSTRAINT, EXEC_DETAIL_DELETE_CONNECTED, nullptr, 0);
            }
            return CN_OK;
        }
        check_end(owner);
    }
    CN_TRY(store_stmt_check(ctx->txn));
    *done = true;
    return CN_OK;
}

static cn_status step(struct runner *self)
{
    uint32_t first = 0;
    uint32_t last = 0;
    stage_bounds(self, self->stage, &first, &last);
    if (self->stop != 0) input_stop(self, first);
    if (self->full[last]) return deliver(self, last);
    if (self->want != SWITCH_NONE) {
        cn_status status = CN_OK;
        if (!chunk_done(self, first, last) && drain_step(self, first, last, &status)) return status;
        return switch_stage(self, self->want == SWITCH_DOWN ? self->stage + 1 : self->stage - 1);
    }
    if (self->finished[last]) {
        if (self->stage + 1 == self->chain.n_stages) {
            if (self->indexes && !self->flushed) CN_TRY(index_flush(self));
            self->flushed = 1;
            if (self->parent == nullptr && self->owner->writes) {
                bool checked = false;
                CN_TRY(end_checks(self->owner, &checked));
                if (!checked) return CN_OK;
            }
            self->done = 1;
            return CN_EOF;
        }
        uint32_t next = self->stage + 1;
        if (self->indexes && self->chain.eager[next]) CN_TRY(index_flush(self));
        CN_TRY(spool_ensure(self, next));
        CN_TRY(exec_spool_seal(spool_at(self, next)));
        self->upstream_done[next] = 1;
        CN_TRY(stage_park(self));
        close_stage_ops(self, self->stage);
        self->saved_below[next] = self->n_saved;
        self->stage = next;
        self->written = 0;
        return stage_start(self);
    }
    for (uint32_t j = last + 1; j-- > first;) {
        if (input_full(self, first, j)) return run_op(self, first, j, true);
        if (input_ended(self, first, j) && !self->finished[j]) return run_op(self, first, j, false);
    }
    /* Only the stage's input can move it now. */
    CN_ASSERT(self->stage > 0 && !self->in_full);
    if (!self->spool_open[self->stage]) {
        if (self->upstream_done[self->stage]) {
            self->input_eof[self->stage] = 1;
            return CN_OK;
        }
        self->want = SWITCH_UP;
        return CN_OK;
    }
    cn_status status = exec_spool_read(spool_at(self, self->stage), batch_of(self->in));
    if (status == CN_OK) {
        self->in_full = 1;
        return CN_OK;
    }
    if (status != CN_EOF) return status;
    if (self->upstream_done[self->stage])
        self->input_eof[self->stage] = 1;
    else
        self->want = SWITCH_UP;
    return CN_OK;
}

struct held_index {
    struct cat_entry entry;
    struct cat_index index; /* its spec borrows entry */
};
static_assert(CTRL_FLUSH + sizeof(struct store_wstate) + sizeof(struct held_index) <= MEM_SLAB_BYTES);

static struct held_index *index_slot(struct stmt *owner, uint32_t i)
{
    return i == 0 ? owner->first_index : (struct held_index *)owner->held.ptr + i - 1;
}

/* The decoded spec borrows its catalog entry, and the store borrows the decoded index. */
static cn_status resume_indexes(struct stmt *owner, mem_slab slab)
{
    owner->held = slab;
    for (uint32_t i = 1; i < owner->n_held; i++) {
        struct held_index *slot = index_slot(owner, i);
        CN_TRY(store_cat_index_decode(&slot->entry, &slot->index));
        CN_TRY(store_index_register(owner->ctx->txn, &owner->ctx->run, slot->index.index_kind, &slot->index));
    }
    return CN_OK;
}

/* Registers the index that a write declares, once per statement. One catalog id names one index or constraint; store
 * itself maintains value indexes and constraints, from the catalog. */
static cn_status index_register(struct runner *self, uint64_t id)
{
    static const uint8_t kinds[] = {CAT_FT_INDEX, CAT_VEC_INDEX, CAT_INDEX, CAT_CONSTRAINT};
    struct stmt *owner = self->owner;
    struct exec_ctx *ctx = self->ctx;
    for (uint32_t i = 0; i < owner->n_held; i++)
        if (index_slot(owner, i)->index.id == id) {
            self->indexes = 1;
            return CN_OK;
        }
    struct cat_entry entry;
    cn_status status = CN_ERR_ENTITY_NOT_FOUND;
    uint32_t kind = 0;
    for (; kind < sizeof kinds && status == CN_ERR_ENTITY_NOT_FOUND; kind++)
        status = store_catalog_get(ctx->txn, kinds[kind], id, &entry);
    CN_TRY(status);
    if (kinds[kind - 1] == CAT_CONSTRAINT) return CN_OK;
    if (owner->n_held == 1 + MEM_SLAB_BYTES / sizeof(struct held_index)) return CN_ERR_MEMORY_LIMIT;
    if (owner->n_held > 0 && owner->held.ptr == nullptr)
        CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &owner->held));
    struct held_index *slot = index_slot(owner, owner->n_held);
    slot->entry = entry;
    CN_TRY(store_cat_index_decode(&slot->entry, &slot->index));
    if (slot->index.index_kind == CAT_INDEX_VALUE) return CN_OK;
    CN_TRY(store_index_register(ctx->txn, &ctx->run, slot->index.index_kind, &slot->index));
    owner->n_held++;
    self->indexes = 1;
    return CN_OK;
}

/* Whether the node is a write operator, or a procedure call whose function declares writes. */
static cn_status node_writes(struct exec_ctx *ctx, const struct plan_node *node, bool *writes)
{
    *writes = (exec_op_decl_get(node->op)->flags & EXEC_OP_WRITES) != 0;
    if (*writes || node->op != PLAN_OP_PROCEDURE_CALL) return CN_OK;
    struct plan_procedure_call params;
    CN_TRY(exec_object_get(ctx, node->params, &params, sizeof params));
    const struct func_entry *entry = exec_func_get(ctx->funcs, params.func);
    *writes = entry != nullptr && entry->side_effect == FUNC_FX_WRITES;
    return CN_OK;
}

static cn_status stmt_store_open(struct stmt *self)
{
    if (!self->store_open) CN_TRY(store_stmt_open(self->ctx->txn, &self->ctx->run));
    store_stmt_count_into(self->ctx->txn, self->ctx->counts);
    self->store_open = 1;
    return CN_OK;
}

cn_status exec_eval_term_id(struct exec_ctx *ctx, uint64_t graph, const val_ref *term, uint64_t *id)
{
    if (ctx->txn == nullptr || ctx->stmt == nullptr) return CN_ERR_INTERNAL;
    struct stmt *self = state(ctx->stmt);
    CN_TRY(stmt_store_open(self));
    if (!self->eval_waiting) {
        bool found = false;
        CN_TRY(store_term_find(ctx->txn, graph, term, &found, id));
        if (found) return CN_OK;
        memset(&self->eval_ws, 0, sizeof self->eval_ws);
    }
    cn_status status = store_intern_n(ctx->txn, &self->eval_ws, ctx->wait, FMT_KS_TERM2ID, 0, graph, 0, term, 1, id);
    self->eval_waiting = status == CN_WAIT;
    return status;
}

cn_status exec_eval_blank_id(struct exec_ctx *ctx, uint64_t *id)
{
    if (ctx->txn == nullptr || ctx->stmt == nullptr) return CN_ERR_INTERNAL;
    struct stmt *self = state(ctx->stmt);
    if (!txn_can_write(ctx->txn)) {
        if (self->blank_next >= EXEC_EPHEMERAL_ID_BASE) return CN_ERR_ID_SPACE;
        *id = EXEC_EPHEMERAL_ID_BASE + self->blank_next++;
        return CN_OK;
    }
    return txn_seq_take(ctx->txn, FMT_SEQ_TERM, 0, 1, ctx->wait, id);
}

/* Opens the statement state of store for a writing chain, and registers each index that a write operator declares it
 * writes. */
static cn_status indexes_register(struct runner *self)
{
    struct exec_ctx *ctx = self->ctx;
    for (uint32_t i = 0; i < self->chain.n_ops; i++) {
        struct plan_node node;
        uint64_t count = 0;
        bool writes = false;
        CN_TRY(exec_node_get(ctx, self->chain.node[i], &node));
        CN_TRY(node_writes(ctx, &node, &writes));
        if (!writes) continue;
        if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
        CN_TRY(stmt_store_open(self->owner));
        self->owner->writes = 1;
        CN_TRY(plan_effect_count(ctx->arena, &node.writes, &count));
        for (uint64_t k = 0; k < count; k++) {
            struct plan_effect effect;
            CN_TRY(plan_effect_at(ctx->arena, &node.writes, k, &effect));
            /* (INDEX, ANY) is for the Eager pass; beside it, opt names each index to register. */
            if (effect.kind == PLAN_EFFECT_INDEX && effect.id != PLAN_ID_ANY) CN_TRY(index_register(self, effect.id));
        }
    }
    return CN_OK;
}

/* Frames. */

static void runner_close(struct runner *self)
{
    struct exec_ctx *ctx = self->ctx;
    for (uint32_t i = 0; i < self->chain.n_ops; i++) {
        if (self->opened[i]) op_at(self, i)->vt->close(op_at(self, i));
        self->owner->extra_out -= self->extra[i];
        out_put(self, i);
    }
    for (uint32_t k = 1; k < self->chain.n_stages; k++)
        if (self->spool_open[k]) exec_spool_close(spool_at(self, k));
    if (self->in.ptr != nullptr) {
        /* only a full input holds references: a spool read that has ended used the slab as its scratch */
        if (self->in_full) exec_batch_unref(ctx->lobs, batch_of(self->in));
        mem_slab_put(ctx->run.runtime, ctx->run.account, self->in);
    }
    if (self->n_saved != 0) pc_array_close(&self->saved);
    pc_array_close(&self->in_cache);
    pc_array_close(&self->once);
    exec_regexes_close(self->regexes);
    mem_slab_put(ctx->run.runtime, ctx->run.account, self->ctrl);
}

/* The slabs that a parked runner keeps: its control slab, its stage input, its full batches and those of its
 * operators. */
/* A runner for root in a new control slab; it runs from its first stage. */
static cn_status runner_open(struct stmt *owner, plan_ref root, struct runner *parent, struct runner **out)
{
    struct exec_ctx *ctx = owner->ctx;
    struct exec_chain chain;
    cn_status status = exec_chain_plan(ctx->arena, ctx->funcs, root, owner->grant_slabs, &chain);
    if (status == CN_ERR_UNSUPPORTED)
        return base_error_set(ctx->run.error, status, 0, "plan shape not run by this version");
    CN_TRY(status);
    /* Parked frames maintain what their stages maintained so that a sub-plan frame grows the grant until it can fit the
     * control slab, its stage input, and its costliest stage beside the slabs currently in use. A grant that cannot
     * grow gets the caller's batches back, which the caller reads again when it resumes. */
    if (parent != nullptr) {
        const uint32_t used = mem_used_of(ctx->run.runtime, ctx->run.account);
        const uint32_t granted = mem_grant_of(ctx->run.runtime, ctx->run.account);
        const uint32_t room = granted > used ? granted - used : 0;
        const uint32_t need = 2 + chain.peak;
        if (room < need && !mem_grant_grow(ctx->run.runtime, ctx->run.account, need - room)) {
            owner->outgrown = true;
            CN_TRY(batches_save(parent));
        }
    }
    mem_slab ctrl;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &ctrl));
    memset(ctrl.ptr, 0, MEM_SLAB_BYTES);
    struct runner *self = ctrl.ptr;
    *self = (struct runner){.ctx = ctx, .owner = owner, .ctrl = ctrl, .parent = parent, .chain = chain};
    if (parent != nullptr) {
        self->depth = parent->depth + 1;
        self->arg = parent->call_arg;
        self->sink = parent->call_out;
    }
    if (parent == nullptr) owner->first_index = (struct held_index *)(void *)(flush_state(self) + 1);
    status = indexes_register(self);
    if (status == CN_OK) status = stage_start(self);
    if (status != CN_OK) {
        runner_close(self);
        return status;
    }
    *out = self;
    return CN_OK;
}

/* Runs the pending sub-plan call of the top frame in a new frame; the caller's stage is parked until it returns. */
static cn_status frame_push(struct stmt *self)
{
    struct runner *caller = self->top;
    struct runner *callee = nullptr;
    CN_TRY(stage_park(caller));
    cn_status status = runner_open(self, caller->call_plan, caller, &callee);
    // The opens pinned arena pages; a turn may push many frames, and the arena holds only a few pins.
    plan_arena_unpin_all(self->ctx->arena);
    CN_TRY(status);
    self->top = callee;
    return CN_OK;
}

/* Adds the counts of an ending sub-plan frame to those that the plan nodes of its operators have from earlier runs. A
 * frame runs once per call, so a node is looked up among the few that the sub-plans hold. */
static cn_status frame_stats_add(struct stmt *self, struct runner *frame)
{
    if (!self->frames_open) {
        CN_TRY(pc_array_open(&self->frames, &self->ctx->run, sizeof(struct frame_stats), PC_HINT_GROW));
        self->frames_open = true;
    }
    // The counts of a feed are those of its sub-plan, which the sub-plan's own frame adds.
    for (uint32_t i = frame->chain.feed; i < frame->chain.n_ops; i++) {
        const exec_op *oper = op_at(frame, i);
        const struct op_stats *add = stats_at(frame, i);
        struct frame_stats entry = {0};
        uint32_t k = 0;
        for (; k < self->n_frame_ops; k++) {
            CN_TRY(pc_array_get(&self->frames, k, &entry));
            if (entry.node == oper->node) break;
        }
        if (k == self->n_frame_ops) {
            entry = (struct frame_stats){.node = oper->node, .stage = frame->chain.stage[i]};
            self->n_frame_ops++;
        }
        entry.counts.rows_in += add->rows_in;
        entry.counts.rows_out += add->rows_out;
        entry.counts.turns += add->turns;
        entry.counts.cpu_ns += add->cpu_ns;
        entry.counts.io_wait_ns += add->io_wait_ns;
        entry.counts.temp_written += add->temp_written;
        entry.counts.temp_read += add->temp_read;
        CN_TRY(pc_array_set(&self->frames, k, &entry));
    }
    return CN_OK;
}

/* Ends the top sub-plan frame: its spool is sealed for the caller, which then makes its call again. */
static cn_status frame_pop(struct stmt *self)
{
    struct runner *callee = self->top;
    struct runner *caller = callee->parent;
    cn_status status = exec_spool_seal(callee->sink);
    if (status == CN_OK && self->ctx->profile != 0) status = frame_stats_add(self, callee);
    runner_close(callee);
    self->top = caller;
    caller->calling = 0;
    return status;
}

cn_status exec_stmt_open(struct exec_stmt *stmt, struct exec_ctx *ctx, plan_ref physical_root, uint32_t grant_slabs)
{
    memset(stmt, 0, sizeof *stmt);
    struct stmt *self = state(stmt);
    *self = (struct stmt){.ctx = ctx, .grant_slabs = grant_slabs};
    ctx->rand_state = ctx->seed;
    cn_status status = pc_array_open(&self->compiled, &ctx->run, 2 * sizeof(uint64_t), 0);
    if (status != CN_OK) {
        self->failed = status;
        return status;
    }
    ctx->compiled = &self->compiled;
    ctx->stmt = stmt;
    status = runner_open(self, physical_root, nullptr, &self->root);
    if (status != CN_OK) {
        self->failed = status;
        return status;
    }
    self->top = self->root;
    return CN_OK;
}

static cn_status turn_step(struct stmt *self)
{
    struct runner *top = self->top;
    if (top == nullptr) return CN_ERR_INTERNAL;
    cn_status status = top->active ? CN_OK : stage_start(top);
    if (status == CN_OK) status = step(top);
    if (status == CN_CALL)
        status = frame_push(self);
    else if (status == CN_EOF && top != self->root)
        status = frame_pop(self);
    // When the grant could not grow for a frame, a refused slab (which a sorter turns into an internal error) means
    // that the nesting outgrew the memory.
    if ((status == CN_ERR_NO_GRANT || status == CN_ERR_INTERNAL) && self->outgrown)
        return base_error_set(self->ctx->run.error, CN_ERR_MEMORY_LIMIT, 0,
                              "nested sub-plans need more memory than is free");
    return status;
}

_Atomic uint32_t exec_test_instances;
_Atomic uint32_t exec_test_progress;

struct instance {
    struct exec_stmt stmt;
    struct exec_ctx ctx;
    struct val_ctx vals;
    struct base_error error;
    struct base_obs obs;
    struct plan_arena arena;
    struct parallel *team;
    struct sch_task *task;
    mem_slab slab;
    cn_status status;
    bool started;
};
static_assert(sizeof(struct instance) <= MEM_SLAB_BYTES);

struct parallel {
    mem_slab slab;
    struct instance *workers[64], *ordered[64];
    uint32_t n, sink, growth, ranges;
    cn_status leader;
    _Atomic uint32_t next, pending;
    struct exec_adj_team adjacency;
    uint64_t cuts[];
};

static void team_close(struct parallel *p, struct run_ctx *run)
{
    for (uint32_t i = 0; i < p->n; i++) {
        struct instance *w = p->workers[i];
        for (uint32_t j = 0; j < BASE_OBS_COUNTERS; j++) base_obs_add(j, atomic_load(&w->obs.n[j]));
        exec_stmt_close(&w->stmt);
        plan_arena_unpin_all(&w->arena);
        exec_lobs_close(w->ctx.lobs);
        mem_slab_put(run->runtime, run->account, w->slab);
    }
    (void)mem_grant_shrink(run->runtime, run->account, p->growth);
    mem_slab_put(run->runtime, run->account, p->slab);
}

static void start_range(struct runner *r, struct parallel *p, uint32_t i)
{
    exec_scan_range(op_at(r, 0), p->cuts[i], p->cuts[i + 1]);
    for (uint32_t j = 0; j < p->sink; j++) {
        r->finished[j] = 0;
        batch_of(r->out[j])->morsel = i;
        batch_of(r->out[j])->batch = 0;
    }
}

/* Claims adjacent morsels together. A partial can then keep the first equal key or tied value. */
static void claim_ranges(struct stmt *s, struct parallel *p, struct instance *w)
{
    uint32_t i = atomic_fetch_add(&p->next, 1);
    if (i) p->ordered[i - 1] = w;
    s->range = i * p->ranges / (p->n + 1);
    s->limit = (i + 1) * p->ranges / (p->n + 1);
    start_range(s->root, p, s->range);
}

static cn_status partial_work(struct stmt *s, struct parallel *p)
{
    s->yield = false;
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < STEPS_PER_TURN && status == CN_OK && !s->yield; i++) {
        if (sch_cancelled(s->ctx->owner)) return CN_ERR_CANCELLED;
        if (input_ended(s->root, 0, p->sink)) {
            if (++s->range >= s->limit) return CN_EOF;
            start_range(s->root, p, s->range);
        }
        status = step(s->root);
    }
    return status == CN_ERR_NO_FRAME ? CN_OK : status;
}

static enum sch_turn_result instance_turn(void *arg, struct sch_wait_desc *wait, cn_status *out)
{
    struct instance *w = arg;
    struct parallel *p = w->team;
    struct stmt *s = state(&w->stmt);
    struct sch *sch = w->ctx.sch;
    if (!w->started) {
        claim_ranges(s, p, w);
        w->started = true;
    }
    struct base_obs *outer = base_obs_now;
    base_obs_now = &w->obs;
    w->ctx.wait = wait;
    cn_status status = partial_work(s, p);
    plan_arena_unpin_all(w->ctx.arena);
    base_obs_now = outer;
    if (status == CN_OK) {
        if (!atomic_load(&exec_test_progress)) atomic_store(&exec_test_progress, 1);
        return SCH_AGAIN;
    }
    if (status == CN_WAIT) return SCH_WAIT;
    w->status = status;
    *out = CN_OK;
    if (atomic_fetch_sub(&p->pending, 1) == 1) sch_wake(sch, &p->pending);
    return SCH_DONE;
}

static bool eligible(struct runner *r, uint64_t rows, uint32_t *sink)
{
    if (r->chain.feed || r->chain.n_stages != 1 || op_at(r, 0)->kind != PLAN_OP_SCAN) return false;
    for (uint32_t i = 0; i < r->chain.n_ops; i++) {
        exec_op *op = op_at(r, i);
        struct plan_node node;
        if (exec_node_get(r->ctx, op->node, &node) != CN_OK || node.row_order == PLAN_ROW_ORDER_SEQUENCE ||
            node.child_count > 1 || !(exec_op_decl_get(op->kind)->flags & EXEC_OP_PARALLEL))
            return false;
        if (!i) continue;
        switch (op->kind) {
        case PLAN_OP_FILTER:
        case PLAN_OP_PROJECT:
        case PLAN_OP_UNIQUE_RELS:
        case PLAN_OP_MULTIWAY_EXPAND:
        case PLAN_OP_EXPAND_INTO: break;
        case PLAN_OP_EXPAND:
            if (!exec_expand_split(op, rows)) return false;
            break;
        case PLAN_OP_TOP_K: *sink = i; return !(node.flags & (PLAN_NODE_SORT_UNIQUE | PLAN_NODE_SORT_COMBINE));
        case PLAN_OP_AGGREGATE:
        case PLAN_OP_HASH_AGG:
        case PLAN_OP_HASH_DISTINCT: *sink = i; return exec_partial_ok(op);
        default: return false;
        }
    }
    return false;
}

static void team_start(struct stmt *s)
{
    struct exec_ctx *ctx = s->ctx;
    struct run_ctx *run = &ctx->run;
    struct runner *r = s->root;
    uint32_t sink;
    if (!ctx->read_only || ctx->serial || !ctx->owner || !ctx->wait || ctx->n_workers < 2 || !ctx->txn ||
        txn_can_write(ctx->txn) || op_at(r, 0)->kind != PLAN_OP_SCAN)
        return;
    uint64_t rows = exec_scan_size(op_at(r, 0));
    if (!eligible(r, rows, &sink)) return;
    // Morsel boundaries depend only on the snapshot, even when a grant admits fewer workers.
    uint32_t ranges = 1;
    const uint32_t capacity = (MEM_SLAB_BYTES - sizeof(struct parallel)) / sizeof(uint64_t) - 1;
    while (ranges * 2 <= capacity && ranges * 2 <= rows / 16000) ranges *= 2;
    if (ranges < 2) return;
    uint32_t n = ctx->n_workers < ranges ? ctx->n_workers : ranges;
    mem_slab slab;
    if (mem_slab_get(run->runtime, run->account, &slab) != CN_OK) return;
    struct parallel *p = slab.ptr;
    memset(p, 0, sizeof *p);
    p->slab = slab;
    p->sink = sink;
    const uint32_t grant = r->chain.peak + GRANT_FIXED + 4;
    for (uint32_t i = 1; i < n; i++) {
        if (!mem_grant_grow(run->runtime, run->account, grant)) break;
        p->growth += grant;
        mem_slab home;
        if (mem_slab_get(run->runtime, run->account, &home) != CN_OK) break;
        struct instance *w = home.ptr;
        memset(w, 0, sizeof *w);
        w->team = p;
        w->slab = home;
        w->ctx = *ctx;
        w->vals.zones = ctx->vals->zones;
        w->vals.pool = ctx->vals->pool;
        w->ctx.vals = &w->vals;
        w->ctx.run.error = &w->error;
        w->ctx.n_workers = 1;
        w->ctx.lobs = nullptr;
        w->ctx.adj_cache = nullptr;
        w->ctx.adj_team = &p->adjacency;
        p->workers[p->n++] = w;
        if (exec_lobs_open(&w->ctx.lobs, &w->ctx.run) != CN_OK ||
            exec_stmt_open(&w->stmt, &w->ctx, r->chain.node[sink], grant) != CN_OK ||
            state(&w->stmt)->root->chain.n_stages != 1) {
            team_close(p, run);
            return;
        }
    }
    p->ranges = ranges;
    if (!p->n || exec_scan_cuts(exec_stmt_source(ctx->stmt), p->ranges, p->cuts) != CN_OK) {
        team_close(p, run);
        return;
    }
    claim_ranges(s, p, nullptr);
    // The opens append expression programs. From this point the pages are immutable, with one pin cache per reader.
    plan_arena_unpin_all(ctx->arena);
    s->team = p;
    ctx->adj_team = &p->adjacency;
    atomic_store(&p->pending, p->n);
    for (uint32_t i = 0; i < p->n; i++) {
        struct instance *w = p->workers[i];
        plan_arena_reader(&w->arena, ctx->arena, &w->ctx.run);
        w->ctx.arena = &w->arena;
        if (sch_task_spawn(ctx->sch, ctx->owner, SCH_CLASS_STATEMENT, instance_turn, w, &w->task) != CN_OK)
            atomic_fetch_sub(&p->pending, 1);
    }
}

static cn_status top_merge(exec_op *dest, exec_op *src)
{
    struct exec_batch *batch = exec_out(src);
    for (;;) {
        cn_status status = src->vt->finish(src);
        if (status != CN_EOF && status != CN_PENDING) CN_TRY(status);
        if (batch->rows) {
            if (exec_lobs_live(exec_op_ctx(src)->lobs)) return CN_ERR_NO_GRANT;
            CN_TRY(dest->vt->push(dest, batch));
            exec_batch_unref(exec_op_ctx(src)->lobs, batch);
            exec_batch_clear(batch);
        }
        if (status == CN_EOF) return CN_OK;
        if (sch_cancelled(exec_op_ctx(dest)->owner)) return CN_ERR_CANCELLED;
    }
}

static cn_status team_merge(struct runner *r, struct parallel *p)
{
    if (r->ctx->serial) return CN_ERR_NO_GRANT;
    exec_op *dest = op_at(r, p->sink);
    for (uint32_t i = 0; i < p->n; i++) {
        struct instance *w = p->ordered[i];
        if (!w || w->status != CN_EOF || w->ctx.serial || exec_lobs_live(w->ctx.lobs)) return CN_ERR_NO_GRANT;
    }
    // Source order keeps the first representative of a group and the serial tie order of a limited sort.
    for (uint32_t i = 0; i < p->n; i++) {
        struct runner *part = state(&p->ordered[i]->stmt)->root;
        exec_op *src = op_at(part, p->sink);
        if (dest->kind == PLAN_OP_TOP_K)
            CN_TRY(top_merge(dest, src));
        else
            CN_TRY(exec_partial_merge(dest, src));
        plan_arena_unpin_all(part->ctx->arena);
        for (uint32_t j = 0; j <= p->sink; j++) {
            struct op_stats *a = stats_at(r, j), *b = stats_at(part, j);
            a->rows_in += b->rows_in;
            a->rows_out += b->rows_out;
            a->turns += b->turns;
            a->cpu_ns += b->cpu_ns;
            a->io_wait_ns += b->io_wait_ns;
            a->temp_written += b->temp_written;
            a->temp_read += b->temp_read;
        }
    }
    atomic_store(&exec_test_instances, p->n + 1);
    for (uint32_t i = 0; i < p->sink; i++) r->finished[i] = 1;
    return CN_OK;
}

static cn_status team_turn(struct stmt *s)
{
    struct parallel *p = s->team;
    struct exec_ctx *ctx = s->ctx;
    if (p->leader == CN_OK) {
        cn_status turn = partial_work(s, p);
        if (turn == CN_OK || turn == CN_WAIT) return turn;
        p->leader = turn;
    }
    uint32_t pending = atomic_load(&p->pending);
    if (pending) {
        sch_wait_arm(ctx->wait, &p->pending, pending);
        return CN_WAIT;
    }
    uint64_t start = ctx->profile ? os_now_monotonic_ns() : 0;
    cn_status status = sch_cancelled(ctx->owner) ? CN_ERR_CANCELLED
                       : p->leader == CN_EOF     ? team_merge(s->root, p)
                                                 : p->leader;
    if (ctx->profile) stats_at(s->root, p->sink)->cpu_ns += os_now_monotonic_ns() - start;
    exec_adj_return(ctx);
    team_close(p, &ctx->run);
    s->team = nullptr;
    if (status == CN_OK || status == CN_ERR_CANCELLED) return status;
    // No output has escaped, so replay on the same snapshot to get the same error as a serial run, or when an extra
    // slab was refused.
    plan_ref root = s->root->chain.node[s->root->chain.n_ops - 1];
    struct exec_stmt *handle = ctx->stmt;
    uint32_t grant = s->grant_slabs;
    exec_stmt_close(handle);
    ctx->serial = 1;
    if (ctx->run.error) base_error_set(ctx->run.error, CN_OK, 0, nullptr);
    return exec_stmt_open(handle, ctx, root, grant);
}

cn_status exec_stmt_turn(struct exec_stmt *stmt)
{
    struct stmt *self = state(stmt);
    if (self->failed != CN_OK) return self->failed;
    if (!self->tried) {
        self->tried = true;
        team_start(self);
    }
    if (self->team) {
        cn_status joined = team_turn(self);
        plan_arena_unpin_all(self->ctx->arena);
        if (self->team || joined != CN_OK) return joined;
    }
    if (self->root->done) return CN_EOF;
    if (self->root->result_ready) return CN_PENDING;
    cn_status status = CN_OK;
    self->yield = false;
    for (uint32_t k = 0; k < STEPS_PER_TURN && status == CN_OK && !self->yield; k++) {
        if (self->ctx->run.cancel != nullptr && atomic_load(self->ctx->run.cancel) != 0)
            status = CN_ERR_CANCELLED;
        else
            status = turn_step(self);
    }
    plan_arena_unpin_all(self->ctx->arena);
    if (status == CN_ERR_NO_FRAME) status = CN_OK;
    if (status != CN_OK && status != CN_PENDING && status != CN_WAIT && status != CN_EOF) self->failed = status;
    return status;
}

cn_status exec_result_take(struct exec_stmt *stmt, mem_slab *out)
{
    struct runner *self = state(stmt)->root;
    CN_ASSERT(self->result_ready);
    uint32_t last = self->chain.n_ops - 1;
    mem_slab taken = self->out[last];
    self->out[last] = (mem_slab){0};
    cn_status status = out_take(self, last);
    if (status != CN_OK) {
        self->out[last] = taken;
        return status;
    }
    *out = taken;
    self->full[last] = 0;
    self->result_ready = 0;
    return CN_OK;
}

cn_status exec_stmt_park_step(struct exec_stmt *stmt, bool *done)
{
    struct stmt *owner = state(stmt);
    struct runner *self = owner->top;
    *done = true;
    if (self == nullptr || !self->active || owner->failed != CN_OK) return CN_OK;
    CN_TRY(stage_park(self));
    for (uint32_t k = 1; k < self->chain.n_stages; k++) {
        if (!self->spool_open[k]) continue;
        CN_TRY(exec_spool_seal(spool_at(self, k)));
        exec_spool_park(spool_at(self, k));
    }
    if (owner->deleted_open) exec_spool_park(&owner->deleted);
    struct run_ctx *run = &self->ctx->run;
    if (owner->check_ids.ptr != nullptr) mem_slab_put(run->runtime, run->account, owner->check_ids);
    if (owner->check_iter.ptr != nullptr) mem_slab_put(run->runtime, run->account, owner->check_iter);
    owner->check_ids = owner->check_iter = (mem_slab){0};
    CN_TRY(batches_save(self));
    for (uint32_t i = 0; i < self->chain.n_ops; i++)
        if (self->opened[i] && op_at(self, i)->vt == &exec_write_vtab) CN_TRY(exec_write_save(op_at(self, i)));
    return save_slab(self, &owner->held);
}

cn_status exec_stmt_commit_prepare(struct exec_stmt *stmt)
{
    struct stmt *self = state(stmt);
    struct exec_ctx *ctx = self->ctx;
    if (self->n_held > 1 && !self->held.ptr) CN_TRY(resume_slabs(self->top));
    if (!self->commit_flushed && self->n_held != 0) {
        CN_TRY(store_index_flush(ctx->txn, &self->commit_ws, ctx->wait, &ctx->run));
        memset(&self->commit_ws, 0, sizeof self->commit_ws);
    }
    self->commit_flushed = true;
    if (self->writes) {
        for (bool done = false; !done;) CN_TRY(end_checks(self, &done));
    }
    self->commit_flushed = false;
    return CN_OK;
}

cn_status exec_stmt_commit_resume(struct exec_stmt *stmt)
{
    struct stmt *self = state(stmt);
    struct exec_ctx *ctx = self->ctx;
    self->eval_waiting = 0;
    if (!self->store_open) return CN_OK;
    self->store_open = 0;
    CN_TRY(stmt_store_open(self));
    for (uint32_t i = 0; i < self->n_held; i++) {
        const struct cat_index *index = &index_slot(self, i)->index;
        CN_TRY(store_index_register(ctx->txn, &ctx->run, index->index_kind, index));
    }
    return CN_OK;
}

void exec_stmt_close(struct exec_stmt *stmt)
{
    struct stmt *self = state(stmt);
    if (self->ctx == nullptr) return;
    while (self->top != nullptr) {
        struct runner *parent = self->top->parent;
        runner_close(self->top);
        self->top = parent;
    }
    if (self->held.ptr != nullptr) mem_slab_put(self->ctx->run.runtime, self->ctx->run.account, self->held);
    exec_effects_close(self->ctx);
    check_end(self);
    exec_adj_close(self->ctx);
    if (self->props.ptr != nullptr) {
        struct run_ctx *run = &self->ctx->run;
        mem_slab *pages = self->props.ptr;
        for (uint32_t i = 0; i < PROP_PAGES; i++)
            if (pages[i].ptr != nullptr) mem_slab_put(run->runtime, run->account, pages[i]);
        mem_slab_put(run->runtime, run->account, self->props);
    }
    pc_array_close(&self->compiled);
    if (self->frames_open) pc_array_close(&self->frames);
    self->ctx->compiled = nullptr;
    self->ctx->stmt = nullptr;
    self->ctx->closed++;
    memset(stmt, 0, sizeof *stmt);
}

static struct exec_op_stats profile_row(uint32_t stage, plan_ref node, const struct op_stats *c)
{
    return (struct exec_op_stats){.stage = stage,
                                  .node = node,
                                  .rows_in = c->rows_in,
                                  .rows_out = c->rows_out,
                                  .turns = c->turns,
                                  .cpu_ns = c->cpu_ns,
                                  .io_wait_ns = c->io_wait_ns,
                                  .temp_written = c->temp_written,
                                  .temp_read = c->temp_read};
}

cn_status exec_stmt_profile(struct exec_stmt *stmt, cn_status (*emit)(void *ctx, const struct exec_op_stats *),
                            void *emit_ctx)
{
    struct stmt *owner = state(stmt);
    struct runner *self = owner->root;
    for (uint32_t i = self != nullptr ? self->chain.feed : 0; self != nullptr && i < self->chain.n_ops; i++) {
        const struct exec_op_stats row = profile_row(self->chain.stage[i], op_at(self, i)->node, stats_at(self, i));
        CN_TRY(emit(emit_ctx, &row));
    }
    for (uint32_t k = 0; k < owner->n_frame_ops; k++) {
        struct frame_stats entry;
        CN_TRY(pc_array_get(&owner->frames, k, &entry));
        const struct exec_op_stats row = profile_row(entry.stage, entry.node, &entry.counts);
        CN_TRY(emit(emit_ctx, &row));
    }
    return CN_OK;
}
