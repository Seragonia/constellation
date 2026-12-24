#include <stdarg.h>
#include <stdio.h>

#include "alg_internal.h"

static const struct alg_desc *const roster[] = {
    &alg_bfs,
    &alg_khop,
    &alg_sssp,
    &alg_closeness,
    &alg_harmonic,
    &alg_apsp,
    &alg_wcc,
    &alg_scc,
    &alg_kcore,
    &alg_msf,
    &alg_topological_sort,
    &alg_has_cycle,
    &alg_coloring,
    &alg_triangle_count,
    &alg_local_clustering,
    &alg_pagerank,
    &alg_label_propagation,
    &alg_random_walk,
    &alg_similarity,
    &alg_betweenness,
    &alg_louvain,
    &alg_leiden,
    &alg_max_flow,
    &alg_min_cut,
    &alg_matching_bipartite,
    &alg_matching_general,
    &alg_check,
};

const struct alg_desc *alg_find(cn_slice name)
{
    for (uint32_t i = 0; i < sizeof roster / sizeof roster[0]; i++) {
        const char *n = roster[i]->name;
        if (strlen(n) == name.len && memcmp(n, name.ptr, name.len) == 0) return roster[i];
    }
    return nullptr;
}

void *alg_self(struct alg_run *run)
{
    return alg_core_of(run)->self;
}

uint64_t alg_node_count(const struct alg_run *run)
{
    return alg_core_of(run)->n_nodes;
}

/* Registration. */

static cn_status reg_add(struct alg_core *core, void *handle, uint8_t kind)
{
    CN_ASSERT(core->n_regs < ALG_STATE_MAX);
    core->regs[core->n_regs++] = (struct alg_reg){.handle = handle, .kind = kind};
    return CN_OK;
}

static void cache_drop(struct alg_core *core, const void *handle)
{
    for (uint32_t i = 0; i < ALG_CACHE_SLOTS; i++)
        if (core->cache[i].arr == handle) core->cache[i].arr = nullptr;
}

/* Parks or closes a sorter; the grant it grew by goes back with its slabs. */
static cn_status sorter_release(struct alg_core *core, struct alg_reg *reg, bool park)
{
    uint32_t grown = sort_growth(reg->handle) - reg->returned;
    cn_status status = CN_OK;
    if (park)
        status = sort_park(reg->handle);
    else
        sort_close(reg->handle);
    if (grown != 0) (void)mem_grant_shrink(core->ctx->runtime, core->ctx->account, grown);
    reg->returned += grown;
    return status;
}

static void reg_close(struct alg_core *core, struct alg_reg *reg)
{
    cache_drop(core, reg->handle);
    switch (reg->kind) {
    case ALG_REG_ARRAY: pc_array_close(reg->handle); break;
    case ALG_REG_PQ: pc_pq_close(reg->handle); break;
    case ALG_REG_SORTER: (void)sorter_release(core, reg, false); break;
    case ALG_REG_QUEUE: pc_queue_close(reg->handle); break;
    case ALG_REG_STACK: pc_stack_close(reg->handle); break;
    }
}

static cn_status core_array(struct alg_core *core, struct pc_array *arr, uint32_t elem, uint64_t hint, bool persist)
{
    CN_ASSERT(elem >= 1 && elem <= PC_ELEM_MAX);
    cache_drop(core, arr);
    CN_TRY(pc_array_open(arr, core->ctx, elem, hint));
    CN_TRY(reg_add(core, arr, ALG_REG_ARRAY));
    core->regs[core->n_regs - 1].elem = elem;
    core->regs[core->n_regs - 1].persist = persist;
    return CN_OK;
}

cn_status alg_read(struct alg_core *core, struct pc_array *arr, uint64_t idx, void *dst)
{
    if (pc_array_slabs(arr) != nullptr) return pc_array_get(arr, idx, dst);
    struct alg_cached *victim = &core->cache[0];
    for (uint32_t i = 0; i < ALG_CACHE_SLOTS; i++) {
        struct alg_cached *slot = &core->cache[i];
        if (slot->arr == arr && idx - slot->first < slot->n) {
            slot->used = ++core->cache_clock;
            memcpy(dst, slot->bytes + (idx - slot->first) * slot->elem, slot->elem);
            return CN_OK;
        }
        if (slot->used < victim->used) victim = slot;
    }
    const struct alg_reg *reg = nullptr;
    for (uint32_t i = 0; i < core->n_regs && reg == nullptr; i++)
        if (core->regs[i].handle == arr) reg = &core->regs[i];
    uint64_t size = pc_array_size(arr);
    if (reg == nullptr || idx >= size) return pc_array_get(arr, idx, dst);
    uint32_t per = ALG_CACHE_BYTES / reg->elem;
    uint64_t first = idx - idx % per;
    uint32_t n = size - first < per ? (uint32_t)(size - first) : per;
    victim->arr = nullptr;
    CN_TRY(pc_array_read_run(arr, first, n, victim->bytes));
    victim->arr = arr;
    victim->first = first;
    victim->n = n;
    victim->elem = reg->elem;
    victim->used = ++core->cache_clock;
    memcpy(dst, victim->bytes + (idx - first) * reg->elem, reg->elem);
    return CN_OK;
}

cn_status alg_write(struct alg_core *core, struct pc_array *arr, uint64_t idx, const void *src)
{
    CN_TRY(pc_array_set(arr, idx, src));
    if (pc_array_slabs(arr) != nullptr) return CN_OK;
    for (uint32_t i = 0; i < ALG_CACHE_SLOTS; i++) {
        struct alg_cached *slot = &core->cache[i];
        if (slot->arr == arr && idx - slot->first < slot->n)
            memcpy(slot->bytes + (idx - slot->first) * slot->elem, src, slot->elem);
    }
    return CN_OK;
}

cn_status alg_state_array(struct alg_run *run, struct pc_array *arr, uint32_t elem_size, bool persist)
{
    return core_array(alg_core_of(run), arr, elem_size, PC_HINT_GROW, persist);
}

cn_status alg_state_pq(struct alg_run *run, struct pc_pq *heap, uint32_t elem_size)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(pc_pq_open(heap, core->ctx, elem_size, ALG_SORT_SLABS));
    return reg_add(core, heap, ALG_REG_PQ);
}

cn_status alg_state_sorter(struct alg_run *run, struct sorter *sorter, const struct sort_spec *spec)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(sort_open(sorter, core->ctx, spec));
    return reg_add(core, sorter, ALG_REG_SORTER);
}

cn_status alg_state_queue(struct alg_run *run, struct pc_queue *queue, uint32_t elem_size)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(pc_queue_open(queue, core->ctx, elem_size));
    return reg_add(core, queue, ALG_REG_QUEUE);
}

cn_status alg_state_stack(struct alg_run *run, struct pc_stack *stack, uint32_t elem_size)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(pc_stack_open(stack, core->ctx, elem_size));
    return reg_add(core, stack, ALG_REG_STACK);
}

void alg_state_close(struct alg_run *run, void *handle)
{
    struct alg_core *core = alg_core_of(run);
    for (uint32_t i = 0; i < core->n_regs; i++) {
        if (core->regs[i].handle != handle) continue;
        reg_close(core, &core->regs[i]);
        core->regs[i] = core->regs[--core->n_regs];
        return;
    }
    CN_ASSERT(false);
}

// NOLINTNEXTLINE(readability-non-const-parameter): sort_combine_fn takes non-const acc and acc_len
cn_status alg_sum_u64(void *, uint8_t *acc, uint32_t *acc_len, const uint8_t *next, uint32_t next_len)
{
    CN_ASSERT(*acc_len == 8 && next_len == 8);
    uint64_t sum = 0, add = 0;
    memcpy(&sum, acc, 8);
    memcpy(&add, next, 8);
    sum += add;
    memcpy(acc, &sum, 8);
    return CN_OK;
}

cn_status alg_sort_add(struct alg_core *core, struct sorter *sorter, const uint8_t *key, uint32_t key_len,
                       const uint8_t *payload, uint32_t payload_len)
{
    // The sorter needs a total order, so equal keys take their arrival number.
    uint32_t slot = 0;
    while (slot < core->n_regs && core->regs[slot].handle != sorter) slot++;
    CN_ASSERT(slot < core->n_regs);
    uint64_t seq = core->regs[slot].seq++;
    bool stored = false;
    CN_TRY(sort_add(sorter, key, key_len, seq, payload, payload_len, &stored));
    if (stored) return CN_OK;
    for (bool done = false; !done;) CN_TRY(sort_spill_step(sorter, &done));
    CN_TRY(sort_add(sorter, key, key_len, seq, payload, payload_len, &stored));
    CN_ASSERT(stored);
    return CN_OK;
}

/* The rank map. */

cn_status alg_node_id(struct alg_run *run, uint64_t rank, uint64_t *node)
{
    return alg_core_id(alg_core_of(run), rank, node);
}

cn_status alg_core_rank(struct alg_core *core, uint64_t node, uint64_t *rank)
{
    if (core->n_nodes == 0 || node < core->id_min || node > core->id_max) return CN_ERR_NOT_FOUND;
    if (core->dense) {
        *rank = node - core->id_min;
        return CN_OK;
    }
    uint64_t base = core->id_min & ~(uint64_t)(ALG_BLOCK_IDS - 1);
    uint64_t off = node - base;
    uint8_t block[ALG_BLOCK_BYTES];
    CN_TRY(alg_read(core, &core->blocks, off / ALG_BLOCK_IDS, block));
    uint32_t bit = (uint32_t)(off % ALG_BLOCK_IDS);
    if ((block[bit / 8] >> (bit % 8) & 1) == 0) return CN_ERR_NOT_FOUND;
    uint64_t below = 0;
    for (uint32_t idx = 0; idx < bit / 64; idx++) {
        uint64_t word = 0;
        memcpy(&word, block + 8 * (size_t)idx, 8);
        below += (uint64_t)__builtin_popcountll(word);
    }
    uint64_t last = 0;
    memcpy(&last, block + 8 * (size_t)(bit / 64), 8);
    if (bit % 64 != 0) below += (uint64_t)__builtin_popcountll(last & ((1ull << (bit % 64)) - 1));
    uint64_t first = 0;
    memcpy(&first, block + 256, 8);
    *rank = first + below;
    return CN_OK;
}

cn_status alg_core_id(struct alg_core *core, uint64_t rank, uint64_t *node)
{
    CN_ASSERT(rank < core->n_nodes);
    if (core->dense) {
        *node = core->id_min + rank;
        return CN_OK;
    }
    return pc_array_get(&core->inv, rank, node);
}

static cn_status node_add(struct alg_core *core, uint64_t id)
{
    if (core->n_nodes == 0) core->id_min = id;
    core->id_max = id;
    return pc_array_set(&core->inv, core->n_nodes++, &id);
}

/* Runs after the ids are in inv. A range without holes needs no map. */
static void nodes_done(struct alg_core *core, struct alg_run *run)
{
    core->dense = core->n_nodes == 0 || core->id_max - core->id_min == core->n_nodes - 1;
    if (core->dense) alg_state_close(run, &core->inv);
    core->build_rank = 0;
    core->phase = core->dense ? ALG_PH_PROJ_ADD : ALG_PH_BLOCKS;
}

static cn_status block_flush(struct alg_core *core, uint64_t index)
{
    CN_TRY(pc_array_set(&core->blocks, index, core->block));
    memset(core->block, 0, sizeof core->block);
    return CN_OK;
}

static cn_status phase_blocks(struct alg_core *core)
{
    uint64_t base = core->id_min & ~(uint64_t)(ALG_BLOCK_IDS - 1);
    if (core->build_rank == 0) {
        CN_TRY(core_array(core, &core->blocks, ALG_BLOCK_BYTES, PC_HINT_GROW, false));
        memset(core->block, 0, sizeof core->block);
        core->build_at = 0;
    }
    for (; core->build_rank < core->n_nodes; core->build_rank++) {
        if (alg_tick(core)) return CN_OK;
        uint64_t id = 0;
        CN_TRY(pc_array_get(&core->inv, core->build_rank, &id));
        uint64_t index = (id - base) / ALG_BLOCK_IDS;
        if (index != core->build_at && core->build_rank > 0) CN_TRY(block_flush(core, core->build_at));
        if (index != core->build_at || core->build_rank == 0) memcpy(core->block + 256, &core->build_rank, 8);
        core->build_at = index;
        uint32_t bit = (uint32_t)((id - base) % ALG_BLOCK_IDS);
        core->block[bit / 8] |= (uint8_t)(1u << (bit % 8));
    }
    CN_TRY(block_flush(core, core->build_at));
    core->build_rank = 0;
    core->phase = ALG_PH_PROJ_ADD;
    return CN_OK;
}

static cn_status phase_nodes(struct alg_core *core, struct alg_run *run)
{
    if (core->build_rank == 0) {
        core->build_rank = 1;
        CN_TRY(core_array(core, &core->inv, 8, PC_HINT_GROW, false));
        alg_scan_init(core, &core->build_scan, FMT_KS_NODE, nullptr, 0);
    }
    for (;;) {
        if (alg_tick(core)) return CN_OK;
        uint32_t row = 0;
        cn_status status = alg_scan_next(core, &core->build_scan, &row);
        if (status == CN_EOF) break;
        CN_TRY(status);
        CN_TRY(node_add(core, core->rows->columns[0][row]));
    }
    alg_scan_suspend(core, &core->build_scan);
    nodes_done(core, run);
    return CN_OK;
}

static cn_status scan_label(struct alg_core *core)
{
    uint64_t id;
    CN_TRY(alg_id_at(&core->labels, core->label_at, &id));
    alg_scan_init(core, &core->build_scan, FMT_KS_LABEL, &id, 1);
    return CN_OK;
}

static cn_status phase_label_sort(struct alg_core *core, struct alg_run *run)
{
    if (core->build_rank == 0) {
        core->build_rank = 1;
        core->label_at = 0;
        const struct sort_spec spec = {.slabs = ALG_SORT_SLABS, .prefix_len = 8, .limit = UINT64_MAX, .unique = true};
        CN_TRY(alg_state_sorter(run, &core->build_sort, &spec));
        if (core->n_labels > 0) CN_TRY(scan_label(core));
    }
    while (core->label_at < core->n_labels) {
        if (alg_tick(core)) return CN_OK;
        uint32_t row = 0;
        cn_status status = alg_scan_next(core, &core->build_scan, &row);
        if (status == CN_EOF) {
            alg_scan_suspend(core, &core->build_scan);
            if (++core->label_at < core->n_labels) CN_TRY(scan_label(core));
            continue;
        }
        CN_TRY(status);
        uint8_t id[8];
        base_put_be64(id, core->rows->columns[1][row]);
        CN_TRY(alg_sort_add(core, &core->build_sort, id, 8, nullptr, 0));
    }
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&core->build_sort, &ready));
    CN_TRY(core_array(core, &core->inv, 8, PC_HINT_GROW, false));
    core->phase = ALG_PH_LABEL_READ;
    return CN_OK;
}

static cn_status phase_label_read(struct alg_core *core, struct alg_run *run)
{
    for (;;) {
        if (alg_tick(core)) return CN_OK;
        cn_slice key, payload;
        cn_status status = sort_next(&core->build_sort, &key, &payload);
        if (status == CN_EOF) break;
        CN_TRY(status);
        CN_TRY(node_add(core, base_be64(key.ptr)));
    }
    alg_state_close(run, &core->build_sort);
    nodes_done(core, run);
    return CN_OK;
}

/* The adjacency. */

void alg_want_adjacency(struct alg_core *core, uint8_t dirs, uint8_t check)
{
    core->adj_dirs = dirs;
    core->adj_check = check;
    core->adj_weighted = core->args.weight_prop != 0;
}

/* What the arrays of n_nodes nodes and the graph's relationships take. */
static uint64_t adj_bytes(const struct alg_core *core, uint64_t n_nodes)
{
    uint64_t dirs = (uint64_t)__builtin_popcount(core->adj_dirs);
    uint64_t entry = (n_nodes <= 1ull << 32 ? 4 : 8) + (core->adj_weighted ? 8 : 0);
    if ((core->desc->flags & ALG_SIMPLE_VIEW) != 0) return 8 * (n_nodes + 1) + 2 * core->est_rels * entry;
    return dirs * (8 * (n_nodes + 1) + core->est_rels * entry);
}

static bool adj_fits(const struct alg_core *core)
{
    uint64_t room = (uint64_t)mem_grow_preview(core->ctx->runtime) * MEM_SLAB_BYTES;
    return core->state_bytes <= room && adj_bytes(core, core->n_nodes) <= room - core->state_bytes;
}

/* The entries not written yet, in the text buffer. */
struct adj_buf {
    uint64_t off[ALG_EDGE_RUN];
    uint64_t far[ALG_EDGE_RUN]; /* packed, far_bytes each */
    double wgt[ALG_EDGE_RUN];
    uint32_t n_off, n;
};
static_assert(sizeof(struct adj_buf) <= ALG_TEXT_BYTES);

static struct adj_buf *adj_buf_of(struct alg_core *core)
{
    return (struct adj_buf *)(void *)core->text;
}

/* The neighbours stay on pages when they would take the room of the state, which is read at random. */
static cn_status adj_start(struct alg_core *core, uint8_t half)
{
    struct alg_adj *adj = &core->adj[half];
    if (core->far_bytes == 0) {
        core->far_bytes = core->n_nodes <= 1ull << 32 ? 4 : 8;
        core->adj_grows = adj_fits(core);
    }
    uint64_t hint = core->adj_grows ? PC_HINT_GROW : 0;
    core->adj_half = half;
    core->build_rank = core->build_at = 0;
    memset(core->text, 0, sizeof(struct adj_buf));
    CN_TRY(core_array(core, &adj->off, 8, PC_HINT_GROW, false));
    CN_TRY(core_array(core, &adj->far, core->far_bytes, hint, false));
    return core->adj_weighted ? core_array(core, &adj->wgt, 8, hint, false) : CN_OK;
}

static cn_status adj_flush_off(struct alg_core *core)
{
    struct adj_buf *buf = adj_buf_of(core);
    CN_TRY(pc_array_write_run(&core->adj[core->adj_half].off, core->build_rank - buf->n_off, buf->n_off, buf->off));
    buf->n_off = 0;
    return CN_OK;
}

static cn_status adj_flush(struct alg_core *core)
{
    struct adj_buf *buf = adj_buf_of(core);
    struct alg_adj *adj = &core->adj[core->adj_half];
    CN_TRY(pc_array_write_run(&adj->far, core->build_at - buf->n, buf->n, buf->far));
    if (core->adj_weighted) CN_TRY(pc_array_write_run(&adj->wgt, core->build_at - buf->n, buf->n, buf->wgt));
    buf->n = 0;
    return CN_OK;
}

/* The offsets of the ranks up to last begin at the next entry. */
static cn_status adj_offsets(struct alg_core *core, uint64_t last)
{
    struct adj_buf *buf = adj_buf_of(core);
    while (core->build_rank <= last) {
        buf->off[buf->n_off++] = core->build_at;
        core->build_rank++;
        if (buf->n_off == ALG_EDGE_RUN) CN_TRY(adj_flush_off(core));
    }
    return CN_OK;
}

/* Entries come by rank. */
static cn_status adj_put(struct alg_core *core, uint64_t rank, uint64_t far, double wgt)
{
    struct adj_buf *buf = adj_buf_of(core);
    CN_TRY(adj_offsets(core, rank));
    if (core->far_bytes == 4) {
        const uint32_t low = (uint32_t)far;
        memcpy((uint8_t *)buf->far + 4 * (size_t)buf->n, &low, 4);
    } else {
        buf->far[buf->n] = far;
    }
    buf->wgt[buf->n++] = wgt;
    core->build_at++;
    return buf->n == ALG_EDGE_RUN ? adj_flush(core) : CN_OK;
}

static cn_status adj_finish(struct alg_core *core)
{
    CN_TRY(adj_offsets(core, core->n_nodes));
    CN_TRY(adj_flush_off(core));
    return adj_flush(core);
}

/* One pass per direction: its keys are already by node, type and neighbour. */
static cn_status phase_adj(struct alg_core *core, struct alg_run *run)
{
    if (!core->adj_open) {
        while (core->adj_half < 2 && (core->adj_dirs & (ALG_DIR_OUT << core->adj_half)) == 0) core->adj_half++;
        if (core->adj_half == 2) {
            core->adj_ready = core->adj_dirs != 0;
            core->phase = ALG_PH_START;
            return CN_OK;
        }
        CN_TRY(adj_start(core, core->adj_half));
        CN_TRY(alg_edges_open(run, &core->build_it, UINT64_MAX, (uint8_t)(ALG_DIR_OUT << core->adj_half)));
        core->adj_open = true;
    }
    for (;;) {
        if (alg_tick(core)) return CN_OK;
        struct alg_edge edge;
        double wgt = 1.0;
        cn_status status = alg_edges_next(&core->build_it, nullptr, &edge);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (core->adj_weighted) CN_TRY(alg_weight_checked(core, &edge, core->adj_check, &wgt));
        core->adj_negative |= wgt < 0.0;
        CN_TRY(adj_put(core, edge.src, edge.dst, wgt));
    }
    alg_edges_close(&core->build_it);
    CN_TRY(adj_finish(core));
    core->adj_open = false;
    core->adj_half++;
    return CN_OK;
}

/* The simple view: the unique neighbour ranks of each node in both directions, without self-loops. */
static cn_status phase_proj_add(struct alg_core *core, struct alg_run *run)
{
    if ((core->desc->flags & ALG_SIMPLE_VIEW) == 0) {
        core->phase = ALG_PH_ADJ;
        return CN_OK;
    }
    if (core->build_rank == 0) {
        core->build_rank = 1;
        const struct sort_spec spec = {.slabs = ALG_SORT_SLABS, .prefix_len = 16, .limit = UINT64_MAX, .unique = true};
        CN_TRY(alg_state_sorter(run, &core->build_sort, &spec));
        CN_TRY(alg_edges_open(run, &core->build_it, UINT64_MAX, ALG_DIR_OUT));
    }
    for (;;) {
        if (alg_tick(core)) return CN_OK;
        struct alg_edge edge;
        cn_status status = alg_edges_next(&core->build_it, nullptr, &edge);
        if (status == CN_EOF) break;
        CN_TRY(status);
        if (edge.src == edge.dst) continue;
        uint8_t key[16];
        base_put_be64(key, edge.src);
        base_put_be64(key + 8, edge.dst);
        CN_TRY(alg_sort_add(core, &core->build_sort, key, 16, nullptr, 0));
        base_put_be64(key, edge.dst);
        base_put_be64(key + 8, edge.src);
        CN_TRY(alg_sort_add(core, &core->build_sort, key, 16, nullptr, 0));
    }
    alg_edges_close(&core->build_it);
    core->phase = ALG_PH_PROJ_SORT;
    return CN_OK;
}

static cn_status phase_proj_sort(struct alg_core *core)
{
    bool ready = false;
    CN_TRY(sort_finish_step(&core->build_sort, &ready));
    if (!ready) return CN_OK;
    // The sorter, last registered, leaves the memory it grew by when the adjacency needs it.
    if (sort_growth(&core->build_sort) != 0 && !adj_fits(core)) {
        CN_TRY(sorter_release(core, &core->regs[core->n_regs - 1], true));
        CN_TRY(sort_unpark(&core->build_sort, ALG_SORT_SLABS));
    }
    CN_TRY(adj_start(core, 0));
    core->phase = ALG_PH_PROJ_READ;
    return CN_OK;
}

static cn_status phase_proj_read(struct alg_core *core, struct alg_run *run)
{
    for (;;) {
        if (alg_tick(core)) return CN_OK;
        cn_slice key, payload;
        cn_status status = sort_next(&core->build_sort, &key, &payload);
        if (status == CN_EOF) break;
        CN_TRY(status);
        CN_TRY(adj_put(core, base_be64(key.ptr), base_be64(key.ptr + 8), 1.0));
    }
    CN_TRY(adj_finish(core));
    core->adj_ready = true;
    alg_state_close(run, &core->build_sort);
    core->phase = ALG_PH_START;
    return CN_OK;
}

/* Open, step, park and close. */

static cn_status core_open(struct alg_run *run, const struct alg_desc *desc, const struct alg_args *args,
                           const struct alg_input *input)
{
    CN_ASSERT(desc->self_bytes <= ALG_SELF_MAX && desc->n_cols <= ALG_COLS_MAX);
    memset(run, 0, sizeof *run);
    mem_slab slab = {nullptr};
    CN_TRY(mem_slab_get(input->ctx->runtime, input->ctx->account, &slab));
    memset(slab.ptr, 0, MEM_SLAB_BYTES);
    struct alg_core *core = slab.ptr;
    ((struct alg_handle *)run->state)->core = core;
    core->control = slab;
    core->desc = desc;
    core->args = *args;
    core->view = input->view;
    core->ctx = input->ctx;
    core->home = (struct store_iter *)((uint8_t *)slab.ptr + ALG_HOME_OFFSET);
    core->rows = (struct fmt_block *)((uint8_t *)slab.ptr + ALG_ROWS_OFFSET);
    core->self = (uint8_t *)slab.ptr + ALG_SELF_OFFSET;
    const uint64_t subject[3] = {0, 0, 0};
    int64_t nodes = 0, rels = 0;
    CN_TRY(store_stat_read(input->view, args->graph, STAT_NODES, subject, &nodes));
    CN_TRY(store_stat_read(input->view, args->graph, STAT_RELS, subject, &rels));
    core->est_nodes = nodes > 0 ? (uint64_t)nodes : 0;
    core->est_rels = rels > 0 ? (uint64_t)rels : 0;
    CN_TRY(alg_list_ids(core, &args->types, &core->types, &core->n_types, &core->all_types));
    CN_TRY(alg_list_ids(core, &args->labels, &core->labels, &core->n_labels, &core->all_labels));
    CN_TRY(alg_list_ids(core, &args->sources, &core->sources, &core->n_sources, &core->all_sources));
    // The lists and the options are borrowed for this call only: plan reads the options, and nothing reads them later.
    core->options = args->options;
    core->args.labels = core->args.types = core->args.sources = core->args.options = val_null();
    if (args->dir > ALG_DIR_BOTH) return alg_fail(core, CN_ERR_ARGUMENT, "direction %u is not 1, 2 or 3", args->dir);
    if (core->args.dir == 0) core->args.dir = ALG_DIR_OUT;
    return CN_OK;
}

static void estimate_finish(const struct alg_core *core, struct alg_estimate *out)
{
    // Beside the state and the adjacency: the rank map's ids, and a directory and a part-filled slab per container.
    const uint64_t adj =
        core->adj_dirs != 0 || (core->desc->flags & ALG_SIMPLE_VIEW) != 0 ? adj_bytes(core, core->est_nodes) : 0;
    const uint64_t fixed = 8 * core->est_nodes + 2ull * ALG_STATE_MAX * MEM_SLAB_BYTES;
    const uint64_t room = (uint64_t)mem_grow_preview(core->ctx->runtime) * MEM_SLAB_BYTES;
    const bool state_fits = fixed <= room && out->state_bytes <= room - fixed;
    out->fits = state_fits && adj <= room - fixed - out->state_bytes;
    if (state_fits && !out->fits) out->page_reads_per_pass = adj / FMT_PAGE_SIZE + 1;
    out->state_bytes += adj;
    double passes = out->passes == UINT64_MAX ? 1.0 : (double)out->passes;
    double per_pass =
        out->fits ? (double)(core->est_rels + core->est_nodes) * 2e-8 : (double)out->page_reads_per_pass * 1e-4;
    out->seconds = passes * per_pass;
}

cn_status alg_estimate(const struct alg_desc *desc, const struct alg_args *args, const struct alg_input *input,
                       struct alg_estimate *out)
{
    struct alg_run run;
    *out = (struct alg_estimate){0};
    cn_status status = core_open(&run, desc, args, input);
    if (status == CN_OK) status = desc->plan(&run, out);
    if (status == CN_OK) {
        alg_core_of(&run)->options = val_null();
        estimate_finish(alg_core_of(&run), out);
    }
    alg_run_close(&run);
    return status;
}

cn_status alg_run_open(struct alg_run *run, const struct alg_desc *desc, const struct alg_args *args,
                       const struct alg_input *input, const struct alg_sink *sink)
{
    cn_status status = core_open(run, desc, args, input);
    struct alg_core *core = alg_core_of(run);
    if (status == CN_OK) {
        core->sink = *sink;
        struct alg_estimate est = {0};
        status = desc->plan(run, &est);
        core->options = val_null();
        core->state_bytes = est.state_bytes;
    }
    if (status != CN_OK) {
        alg_run_close(run);
        return status;
    }
    core->phase = core->all_labels ? ALG_PH_NODES : ALG_PH_LABEL_SORT;
    return CN_OK;
}

/* State images. */

enum : uint32_t { IMAGE_MAGIC = 0x49474c41 /* "ALGI" */ };

struct image_head {
    uint32_t magic, version;
    uint64_t major, minor, units;
    uint32_t self_bytes, n_arrays;
};

struct image_array {
    uint32_t offset, elem;
    uint64_t count;
    uint64_t persist; /* a whole word: the record has no padding to leave unset */
};

static bool in_self(const struct alg_core *core, const void *handle)
{
    const uint8_t *self = core->self, *ptr = handle;
    return ptr >= self && ptr < self + core->desc->self_bytes;
}

/* The number of elements in a chunk: as many as fit the text buffer, which no run uses between turns. */
static uint64_t chunk_elems(uint32_t elem, uint64_t left)
{
    uint64_t room = ALG_TEXT_BYTES / elem;
    return left < room ? left : room;
}

static cn_status save_head(struct alg_core *core, const struct alg_image_io *out)
{
    if (core->phase != ALG_PH_RUN || core->iters_open != 0)
        return alg_fail(core, CN_ERR_INTERNAL, "%s saves its state outside a unit end", core->desc->name);
    struct image_head head = {.magic = IMAGE_MAGIC,
                              .version = core->desc->version,
                              .major = core->pos.major,
                              .minor = core->pos.minor,
                              .units = core->units,
                              .self_bytes = core->desc->self_bytes};
    for (uint32_t i = 0; i < core->n_regs; i++) {
        if (!in_self(core, core->regs[i].handle)) continue;
        if (core->regs[i].kind != ALG_REG_ARRAY)
            return alg_fail(core, CN_ERR_INTERNAL, "%s holds a container other than an array at a unit end",
                            core->desc->name);
        head.n_arrays++;
    }
    CN_TRY(out->write(out->ctx, (cn_slice){(const uint8_t *)&head, sizeof head}));
    core->image_stage = 1;
    return CN_OK;
}

/* One step of the image: the head, the self block, an array's record or one chunk of its elements. */
static cn_status save_part(struct alg_core *core, const struct alg_image_io *out, bool *done)
{
    if (core->image_stage == 0) return save_head(core, out);
    if (core->image_stage == 1) {
        CN_TRY(out->write(out->ctx, (cn_slice){core->self, core->desc->self_bytes}));
        core->image_stage = 2;
        core->image_reg = 0;
        core->image_at = UINT64_MAX;
        return CN_OK;
    }
    while (core->image_reg < core->n_regs && !in_self(core, core->regs[core->image_reg].handle)) core->image_reg++;
    if (core->image_reg == core->n_regs) {
        core->image_stage = 0;
        *done = true;
        return CN_OK;
    }
    struct alg_reg *reg = &core->regs[core->image_reg];
    struct pc_array *arr = reg->handle;
    uint64_t count = pc_array_size(arr);
    uint32_t elem = reg->elem;
    if (core->image_at == UINT64_MAX) {
        const struct image_array rec = {.offset = (uint32_t)((uint8_t *)reg->handle - (uint8_t *)core->self),
                                        .elem = elem,
                                        .count = count,
                                        .persist = reg->persist};
        CN_TRY(out->write(out->ctx, (cn_slice){(const uint8_t *)&rec, sizeof rec}));
        core->image_at = 0;
    }
    if (!reg->persist || core->image_at == count) {
        core->image_reg++;
        core->image_at = UINT64_MAX;
        return CN_OK;
    }
    uint64_t n = chunk_elems(elem, count - core->image_at);
    for (uint64_t i = 0; i < n; i++) CN_TRY(alg_get(arr, core->image_at + i, core->text + i * elem));
    CN_TRY(out->write(out->ctx, (cn_slice){core->text, (size_t)(n * elem)}));
    core->image_at += n;
    return CN_OK;
}

cn_status alg_run_save(struct alg_run *run, const struct alg_image_io *out, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    *done = false;
    if (core->status != CN_OK) return core->status;
    alg_scans_suspend(core);
    cn_status status = CN_OK;
    for (uint32_t turn = 0; turn < ALG_TURN_WORK && !*done && status == CN_OK; turn++)
        status = save_part(core, out, done);
    if (status != CN_OK && status != CN_WAIT) core->status = status;
    return status;
}

void alg_run_restore(struct alg_run *run, const struct alg_image_io *image)
{
    struct alg_core *core = alg_core_of(run);
    core->image = *image;
    core->stop_at_unit = true;
}

void alg_run_stop_at_units(struct alg_run *run)
{
    alg_core_of(run)->stop_at_unit = true;
}

bool alg_run_at_unit(const struct alg_run *run)
{
    return alg_core_of(run)->at_unit;
}

static cn_status restore_fail(struct alg_core *core)
{
    return alg_fail(core, CN_ERR_CORRUPT_PAGE, "the stored state of %s does not match its definition",
                    core->desc->name);
}

/* One step of reading the image back, in the order save wrote it. */
static cn_status restore_part(struct alg_core *core)
{
    const struct alg_image_io *src = &core->image;
    if (core->image_stage == 0) {
        struct image_head head;
        CN_TRY(src->read(src->ctx, (uint8_t *)&head, sizeof head));
        if (head.magic != IMAGE_MAGIC || head.version != core->desc->version ||
            head.self_bytes != core->desc->self_bytes)
            return restore_fail(core);
        core->pos = (struct alg_pos){head.major, head.minor};
        core->units = head.units;
        core->image_at = head.n_arrays;
        core->image_stage = 1;
        return CN_OK;
    }
    if (core->image_stage == 1) {
        CN_TRY(src->read(src->ctx, core->self, core->desc->self_bytes));
        core->image_reg = (uint32_t)core->image_at;
        core->image_at = UINT64_MAX;
        core->image_stage = 2;
        return CN_OK;
    }
    if (core->image_at == UINT64_MAX) {
        if (core->image_reg == 0) {
            core->image_stage = 0;
            core->phase = ALG_PH_RUN;
            return CN_OK;
        }
        struct image_array rec;
        CN_TRY(src->read(src->ctx, (uint8_t *)&rec, sizeof rec));
        if (rec.elem == 0 || rec.elem > PC_ELEM_MAX || rec.offset > core->desc->self_bytes - sizeof(struct pc_array) ||
            core->n_regs == ALG_STATE_MAX)
            return restore_fail(core);
        // The open overwrites the stale handle the self block brought back.
        struct pc_array *arr = (struct pc_array *)((uint8_t *)core->self + rec.offset);
        CN_TRY(core_array(core, arr, rec.elem, PC_HINT_GROW, rec.persist != 0));
        core->image_at = rec.persist ? 0 : UINT64_MAX;
        core->image_count = rec.count;
        if (!rec.persist) core->image_reg--;
        return CN_OK;
    }
    struct alg_reg *reg = &core->regs[core->n_regs - 1];
    struct pc_array *arr = reg->handle;
    uint32_t elem = reg->elem;
    if (core->image_at == core->image_count) {
        core->image_reg--;
        core->image_at = UINT64_MAX;
        return CN_OK;
    }
    uint64_t n = chunk_elems(elem, core->image_count - core->image_at);
    CN_TRY(src->read(src->ctx, core->text, (uint32_t)(n * elem)));
    for (uint64_t i = 0; i < n; i++) CN_TRY(alg_set(arr, core->image_at + i, core->text + i * elem));
    core->image_at += n;
    return CN_OK;
}

static cn_status restore_step(struct alg_core *core)
{
    while (core->phase == ALG_PH_RESTORE && !alg_tick(core)) CN_TRY(restore_part(core));
    return CN_OK;
}

static cn_status step_phases(struct alg_core *core, struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    while (core->work < ALG_TURN_WORK) {
        uint8_t phase = core->phase;
        switch (phase) {
        case ALG_PH_NODES: CN_TRY(phase_nodes(core, run)); break;
        case ALG_PH_LABEL_SORT: CN_TRY(phase_label_sort(core, run)); break;
        case ALG_PH_LABEL_READ: CN_TRY(phase_label_read(core, run)); break;
        case ALG_PH_BLOCKS: CN_TRY(phase_blocks(core)); break;
        case ALG_PH_PROJ_ADD: CN_TRY(phase_proj_add(core, run)); break;
        case ALG_PH_PROJ_SORT: CN_TRY(phase_proj_sort(core)); break;
        case ALG_PH_PROJ_READ: CN_TRY(phase_proj_read(core, run)); break;
        case ALG_PH_ADJ: CN_TRY(phase_adj(core, run)); break;
        case ALG_PH_START:
            if (core->image.read != nullptr) {
                core->phase = ALG_PH_RESTORE;
                break;
            }
            CN_TRY(core->desc->start(run));
            core->phase = ALG_PH_RUN;
            break;
        case ALG_PH_RESTORE: CN_TRY(restore_step(core)); break;
        case ALG_PH_RUN: {
            bool finished = false;
            cn_status status = core->desc->step(run, wait, &finished);
            // A last row may fill the sink, but the run is still done.
            if (finished && (status == CN_OK || status == CN_PENDING)) core->phase = ALG_PH_DONE;
            return status;
        }
        default: *done = true; return CN_OK;
        }
        if (core->phase == phase && core->work < ALG_TURN_WORK) return CN_OK;
    }
    return CN_OK;
}

/* Arrays go to pages, in the order they were opened, while the grant is asked for slabs. */
static cn_status give_back(struct alg_core *core)
{
    for (uint32_t i = 0; i < core->n_regs; i++) {
        if (mem_grant_shrink_request(core->ctx->runtime, core->ctx->account) == 0) break;
        if (core->regs[i].kind == ALG_REG_ARRAY) CN_TRY(pc_array_park(core->regs[i].handle));
    }
    return CN_OK;
}

cn_status alg_run_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done)
{
    struct alg_core *core = alg_core_of(run);
    *done = false;
    if (core->status != CN_OK) return core->status;
    if (core->ctx->cancel != nullptr && atomic_load_explicit(core->ctx->cancel, memory_order_acquire) != 0)
        core->status = alg_fail(core, CN_ERR_CANCELLED, "the algorithm was cancelled");
    core->work = 0;
    core->at_unit = false;
    if (core->status == CN_OK) core->status = give_back(core);
    cn_status status = core->status != CN_OK ? core->status : step_phases(core, run, wait, done);
    if (core->phase == ALG_PH_DONE) *done = true;
    alg_scans_suspend(core);
    if (status != CN_OK && status != CN_PENDING && status != CN_WAIT) core->status = status;
    return status;
}

cn_status alg_emit(struct alg_run *run, const val_ref *row, uint32_t n_cols)
{
    struct alg_core *core = alg_core_of(run);
    CN_ASSERT(n_cols == core->desc->n_cols);
    cn_status status = core->sink.row(core->sink.ctx, core->pos, row, n_cols);
    if (status == CN_OK || status == CN_PENDING) core->pos.minor++;
    return status;
}

void alg_unit_end(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    core->units++;
    core->at_unit = core->stop_at_unit;
    if (core->pos.minor == 0) return;
    core->pos.major++;
    core->pos.minor = 0;
}

cn_status alg_run_park(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    if (core == nullptr) return CN_OK;
    alg_scans_suspend(core);
    for (uint32_t i = 0; i < core->n_regs; i++) {
        struct alg_reg *reg = &core->regs[i];
        switch (reg->kind) {
        case ALG_REG_ARRAY: CN_TRY(pc_array_park(reg->handle)); break;
        case ALG_REG_PQ: CN_TRY(pc_pq_park(reg->handle)); break;
        case ALG_REG_SORTER: CN_TRY(sorter_release(core, reg, true)); break;
        case ALG_REG_QUEUE:
        case ALG_REG_STACK: break;
        }
    }
    return CN_OK;
}

cn_status alg_run_unpark(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    if (core == nullptr) return CN_OK;
    for (uint32_t i = 0; i < core->n_regs; i++) {
        struct alg_reg *reg = &core->regs[i];
        if (reg->kind == ALG_REG_PQ) CN_TRY(pc_pq_unpark(reg->handle, ALG_SORT_SLABS));
        if (reg->kind == ALG_REG_SORTER) CN_TRY(sort_unpark(reg->handle, ALG_SORT_SLABS));
    }
    return CN_OK;
}

void alg_run_close(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    if (core == nullptr) return;
    alg_scans_suspend(core);
    while (core->n_regs > 0) reg_close(core, &core->regs[--core->n_regs]);
    struct alg_ids *lists[] = {&core->sources, &core->types, &core->labels, &core->targets};
    for (uint32_t i = 0; i < 4; i++)
        if (lists[i]->paged) pc_array_close(&lists[i]->pages);
    mem_slab_put(core->ctx->runtime, core->ctx->account, core->control);
    memset(run, 0, sizeof *run);
}

cn_status alg_fail(struct alg_core *core, cn_status code, const char *fmt, ...)
{
    char msg[ALG_MSG_BYTES];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    return base_error_set(core->ctx->error, code, 0, msg);
}
