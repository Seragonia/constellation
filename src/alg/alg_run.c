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

// cppcheck-suppress-begin constParameterPointer ; alg.h fixes these signatures; callers write the run's state through
// them
void *alg_self(struct alg_run *run)
{
    return alg_core_of(run)->self;
}

const struct alg_args *alg_args_of(const struct alg_run *run)
{
    return &alg_core_of(run)->args;
}

uint64_t alg_node_count(const struct alg_run *run)
{
    return alg_core_of(run)->n_nodes;
}

/* Registration and the slab budget. */

static cn_status reg_add(struct alg_core *core, void *handle, uint8_t kind, bool persist, uint32_t slabs)
{
    CN_ASSERT(core->n_regs < ALG_STATE_MAX);
    core->regs[core->n_regs++] = (struct alg_reg){.handle = handle, .slabs = slabs, .kind = kind, .persist = persist};
    core->held += slabs;
    return CN_OK;
}

static void cache_drop(struct alg_core *core, const void *handle)
{
    for (uint32_t i = 0; i < ALG_CACHE_SLOTS; i++)
        if (core->cache[i].arr == handle) core->cache[i].arr = nullptr;
}

static void reg_close(struct alg_core *core, struct alg_reg *reg)
{
    cache_drop(core, reg->handle);
    switch (reg->kind) {
    case ALG_REG_ARRAY: pc_array_close(reg->handle); break;
    case ALG_REG_PQ: pc_pq_close(reg->handle); break;
    case ALG_REG_SORTER: sort_close(reg->handle); break;
    case ALG_REG_QUEUE: pc_queue_close(reg->handle); break;
    case ALG_REG_STACK: pc_stack_close(reg->handle); break;
    default: {
        struct tmp_stream *stream = reg->handle;
        if (reg->saved && tmp_stream_load(core->ctx, reg->image, stream) != CN_OK) {
            // A saved stream that does not load again owns nothing the drop can find; the space reclaims it at close.
            *stream = (struct tmp_stream){0};
        }
        tmp_stream_drop(stream);
        break;
    }
    }
    core->held -= reg->slabs;
}

static cn_status core_array(struct alg_core *core, struct pc_array *arr, uint64_t n, uint32_t elem, bool persist)
{
    CN_ASSERT(elem >= 1 && elem <= PC_ELEM_MAX);
    uint64_t need = n / (MEM_SLAB_BYTES / elem) + 1;
    bool fits = n > 0 && need <= 8192 && core->held + need + 1 + ALG_RESERVE_SLABS <= core->budget;
    cache_drop(core, arr);
    CN_TRY(pc_array_open(arr, core->ctx, elem, fits ? n : 0));
    CN_TRY(reg_add(core, arr, ALG_REG_ARRAY, persist, fits ? (uint32_t)need + 1 : 0));
    core->regs[core->n_regs - 1].elem = elem;
    return CN_OK;
}

cn_status alg_read(struct alg_core *core, struct pc_array *arr, uint64_t idx, void *dst)
{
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
    // In-grant arrays read without a fix, so only paged ones are worth a block.
    const struct alg_reg *reg = nullptr;
    for (uint32_t i = 0; i < core->n_regs && reg == nullptr; i++)
        if (core->regs[i].handle == arr) reg = &core->regs[i];
    uint64_t size = pc_array_size(arr);
    if (reg == nullptr || reg->slabs != 0 || idx >= size) return pc_array_get(arr, idx, dst);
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
    for (uint32_t i = 0; i < ALG_CACHE_SLOTS; i++) {
        struct alg_cached *slot = &core->cache[i];
        if (slot->arr == arr && idx - slot->first < slot->n)
            memcpy(slot->bytes + (idx - slot->first) * slot->elem, src, slot->elem);
    }
    return CN_OK;
}

cn_status alg_state_array(struct alg_run *run, struct pc_array *arr, uint64_t n, uint32_t elem_size, bool persist)
{
    return core_array(alg_core_of(run), arr, n, elem_size, persist);
}

cn_status alg_state_pq(struct alg_run *run, struct pc_pq *heap, uint32_t elem_size)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(pc_pq_open(heap, core->ctx, elem_size, ALG_SORT_SLABS));
    return reg_add(core, heap, ALG_REG_PQ, false, 0);
}

cn_status alg_state_sorter(struct alg_run *run, struct sorter *sorter, const struct sort_spec *spec)
{
    struct alg_core *core = alg_core_of(run);
    // The reserve holds 4 slabs; half the budget no array holds widens the merge fan-in, half stays for arrays.
    uint32_t spare = core->budget > core->held + ALG_RESERVE_SLABS ? core->budget - core->held - ALG_RESERVE_SLABS : 0;
    uint32_t extra = spare / 2 < ALG_SORT_SLABS_MAX - spec->slabs ? spare / 2 : ALG_SORT_SLABS_MAX - spec->slabs;
    struct sort_spec sized = *spec;
    sized.slabs += extra;
    CN_TRY(sort_open(sorter, core->ctx, &sized));
    return reg_add(core, sorter, ALG_REG_SORTER, false, extra);
}

cn_status alg_state_queue(struct alg_run *run, struct pc_queue *queue, uint32_t elem_size)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(pc_queue_open(queue, core->ctx, elem_size));
    return reg_add(core, queue, ALG_REG_QUEUE, false, 0);
}

cn_status alg_state_stack(struct alg_run *run, struct pc_stack *stack, uint32_t elem_size)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(pc_stack_open(stack, core->ctx, elem_size));
    return reg_add(core, stack, ALG_REG_STACK, false, 0);
}

cn_status alg_state_stream(struct alg_run *run, struct tmp_stream *stream, enum tmp_mode mode)
{
    struct alg_core *core = alg_core_of(run);
    CN_TRY(tmp_stream_create(core->ctx, mode, stream));
    return reg_add(core, stream, ALG_REG_STREAM, false, 0);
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
// cppcheck-suppress-end constParameterPointer

// cppcheck-suppress constParameterPointer ; the combine callback's type takes acc_len as a non-const pointer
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
    // The sorter needs a total order: equal keys take their arrival number.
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

// cppcheck-suppress-begin constParameterPointer ; alg.h fixes these signatures; callers write the run's state through
// them
cn_status alg_node_rank(struct alg_run *run, uint64_t node, uint64_t *rank)
{
    return alg_core_rank(alg_core_of(run), node, rank);
}

cn_status alg_node_id(struct alg_run *run, uint64_t rank, uint64_t *node)
{
    return alg_core_id(alg_core_of(run), rank, node);
}
// cppcheck-suppress-end constParameterPointer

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
    CN_TRY(pc_array_get(&core->blocks, off / ALG_BLOCK_IDS, block));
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

/* After the ids are in inv: a range without holes needs no map. */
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
        CN_TRY(core_array(core, &core->blocks, (core->id_max - base) / ALG_BLOCK_IDS + 1, ALG_BLOCK_BYTES, false));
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
        CN_TRY(core_array(core, &core->inv, core->est_nodes, 8, false));
        alg_scan_init(core, &core->build_scan, FMT_KS_NODE, nullptr, 0);
    }
    for (;;) {
        if (alg_tick(core)) return CN_OK;
        cn_slice key, value;
        cn_status status = alg_scan_next(core, &core->build_scan, &key, &value);
        if (status == CN_EOF) break;
        CN_TRY(status);
        CN_TRY(node_add(core, alg_key_u64(key, 0)));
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
        cn_slice key, value;
        cn_status status = alg_scan_next(core, &core->build_scan, &key, &value);
        if (status == CN_EOF) {
            alg_scan_suspend(core, &core->build_scan);
            if (++core->label_at < core->n_labels) CN_TRY(scan_label(core));
            continue;
        }
        CN_TRY(status);
        uint8_t id[8];
        alg_be64(id, alg_key_u64(key, 1));
        CN_TRY(alg_sort_add(core, &core->build_sort, id, 8, nullptr, 0));
    }
    for (bool ready = false; !ready;) CN_TRY(sort_finish_step(&core->build_sort, &ready));
    CN_TRY(core_array(core, &core->inv, core->est_nodes, 8, false));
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
        CN_TRY(node_add(core, alg_rd_be64(key.ptr)));
    }
    alg_state_close(run, &core->build_sort);
    nodes_done(core, run);
    return CN_OK;
}

/* The simple view: unique neighbour ranks of each node in both directions, without self-loops. */
static cn_status phase_proj_add(struct alg_core *core, struct alg_run *run)
{
    if ((core->desc->flags & ALG_SIMPLE_VIEW) == 0) {
        core->phase = ALG_PH_START;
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
        alg_be64(key, edge.src);
        alg_be64(key + 8, edge.dst);
        CN_TRY(alg_sort_add(core, &core->build_sort, key, 16, nullptr, 0));
        alg_be64(key, edge.dst);
        alg_be64(key + 8, edge.src);
        CN_TRY(alg_sort_add(core, &core->build_sort, key, 16, nullptr, 0));
    }
    alg_edges_close(&core->build_it);
    core->phase = ALG_PH_PROJ_SORT;
    return CN_OK;
}

static cn_status phase_proj_sort(struct alg_core *core, struct alg_run *run)
{
    bool ready = false;
    CN_TRY(sort_finish_step(&core->build_sort, &ready));
    if (!ready) return CN_OK;
    CN_TRY(alg_state_array(run, &core->adj_off, core->n_nodes + 1, 8, false));
    CN_TRY(alg_state_array(run, &core->adj, 2 * core->est_rels, 8, false));
    core->build_rank = 0;
    core->build_at = 0;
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
        uint64_t from = alg_rd_be64(key.ptr);
        for (; core->build_rank <= from; core->build_rank++)
            CN_TRY(alg_set_u64(&core->adj_off, core->build_rank, core->build_at));
        CN_TRY(alg_set_u64(&core->adj, core->build_at++, alg_rd_be64(key.ptr + 8)));
    }
    for (; core->build_rank <= core->n_nodes; core->build_rank++)
        CN_TRY(alg_set_u64(&core->adj_off, core->build_rank, core->build_at));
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
    core->budget = input->budget_slabs;
    core->homes = (struct store_iter *)((uint8_t *)slab.ptr + ALG_HOMES_OFFSET);
    core->self = (uint8_t *)slab.ptr + ALG_SELF_OFFSET;
    for (uint32_t home = 0; home < ALG_HOMES; home++) core->home_owner[home] = nullptr;
    const uint64_t subject[3] = {0, 0, 0};
    int64_t nodes = 0, rels = 0;
    CN_TRY(store_stat_read(input->view, args->graph, STAT_NODES, subject, &nodes));
    CN_TRY(store_stat_read(input->view, args->graph, STAT_RELS, subject, &rels));
    core->est_nodes = nodes > 0 ? (uint64_t)nodes : 0;
    core->est_rels = rels > 0 ? (uint64_t)rels : 0;
    CN_TRY(alg_list_ids(core, &args->types, &core->types, &core->n_types, &core->all_types));
    CN_TRY(alg_list_ids(core, &args->labels, &core->labels, &core->n_labels, &core->all_labels));
    CN_TRY(alg_list_ids(core, &args->sources, &core->sources, &core->n_sources, &core->all_sources));
    // The lists and the options are borrowed for this call only: plan reads the options, nothing reads them later.
    core->options = args->options;
    core->args.labels = core->args.types = core->args.sources = core->args.options = alg_null_value();
    if (args->dir > ALG_DIR_BOTH) return alg_fail(core, CN_ERR_ARGUMENT, "direction %u is not 1, 2 or 3", args->dir);
    if (core->args.dir == 0) core->args.dir = ALG_DIR_OUT;
    return CN_OK;
}

static void estimate_finish(const struct alg_core *core, struct alg_estimate *out)
{
    uint64_t room = core->budget > ALG_RESERVE_SLABS ? (uint64_t)(core->budget - ALG_RESERVE_SLABS) : 0;
    out->fits = out->state_bytes <= room * MEM_SLAB_BYTES;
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
        alg_core_of(&run)->options = alg_null_value();
        estimate_finish(alg_core_of(&run), out);
    }
    alg_run_close(&run);
    return status;
}

cn_status alg_run_open(struct alg_run *run, const struct alg_desc *desc, const struct alg_args *args,
                       const struct alg_input *input, const struct alg_sink *sink)
{
    CN_ASSERT(input->budget_slabs >= ALG_SLABS_MIN);
    cn_status status = core_open(run, desc, args, input);
    struct alg_core *core = alg_core_of(run);
    if (status == CN_OK) {
        core->sink = *sink;
        struct alg_estimate est = {0};
        status = desc->plan(run, &est);
        core->options = alg_null_value();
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

/* The elements of a chunk: as many as fit the text buffer, which no run uses between turns. */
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

// cppcheck-suppress-begin constParameterPointer ; alg_internal.h fixes these signatures; the run's core is written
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
// cppcheck-suppress-end constParameterPointer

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
        CN_TRY(core_array(core, arr, rec.count, rec.elem, rec.persist != 0));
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
        case ALG_PH_PROJ_SORT: CN_TRY(phase_proj_sort(core, run)); break;
        case ALG_PH_PROJ_READ: CN_TRY(phase_proj_read(core, run)); break;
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
            // A last row may fill the sink: the run is still done.
            if (finished && (status == CN_OK || status == CN_PENDING)) core->phase = ALG_PH_DONE;
            return status;
        }
        default: *done = true; return CN_OK;
        }
        if (core->phase == phase && core->work < ALG_TURN_WORK) return CN_OK;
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
    cn_status status = core->status != CN_OK ? core->status : step_phases(core, run, wait, done);
    if (core->phase == ALG_PH_DONE) *done = true;
    alg_scans_suspend(core);
    if (status != CN_OK && status != CN_PENDING && status != CN_WAIT) core->status = status;
    return status;
}

// cppcheck-suppress-begin constParameterPointer ; alg.h fixes these signatures; callers write the run's state through
// them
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
// cppcheck-suppress-end constParameterPointer

// cppcheck-suppress-begin constParameterPointer ; alg.h fixes these signatures; callers write the run's state through
// them
cn_status alg_run_park(struct alg_run *run)
{
    struct alg_core *core = alg_core_of(run);
    if (core == nullptr) return CN_OK;
    alg_scans_suspend(core);
    for (uint32_t i = 0; i < core->n_regs; i++) {
        struct alg_reg *reg = &core->regs[i];
        switch (reg->kind) {
        case ALG_REG_ARRAY:
            CN_TRY(pc_array_park(reg->handle));
            core->held -= reg->slabs;
            reg->slabs = 0;
            break;
        case ALG_REG_PQ: CN_TRY(pc_pq_park(reg->handle)); break;
        case ALG_REG_SORTER: CN_TRY(sort_park(reg->handle)); break;
        case ALG_REG_QUEUE:
        case ALG_REG_STACK: break;
        default: {
            struct tmp_stream *stream = reg->handle;
            if (!reg->saved && stream->sealed && stream->status == CN_OK) {
                tmp_stream_save(stream, reg->image);
                reg->saved = true;
            }
            break;
        }
        }
    }
    return CN_OK;
}

cn_status alg_run_unpark(struct alg_run *run, uint32_t slabs)
{
    struct alg_core *core = alg_core_of(run);
    if (core == nullptr) return CN_OK;
    core->budget = slabs > core->budget ? slabs : core->budget;
    for (uint32_t i = 0; i < core->n_regs; i++) {
        struct alg_reg *reg = &core->regs[i];
        if (reg->kind == ALG_REG_PQ) CN_TRY(pc_pq_unpark(reg->handle, ALG_SORT_SLABS));
        if (reg->kind == ALG_REG_SORTER) CN_TRY(sort_unpark(reg->handle, ALG_SORT_SLABS + reg->slabs));
        if (reg->kind == ALG_REG_STREAM && reg->saved) {
            CN_TRY(tmp_stream_load(core->ctx, reg->image, reg->handle));
            reg->saved = false;
        }
    }
    return CN_OK;
}
// cppcheck-suppress-end constParameterPointer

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
