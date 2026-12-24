/* The bulk loader's job: the open, the phase driver, the table accessors and the close. Each pass is in its own
 * file. */
#include <string.h>

#include "ld_internal.h"

static struct ld_state *state_of(struct ld_job *job)
{
    return (struct ld_state *)(void *)job->state;
}

void ld_position(uint8_t key[12], uint32_t source, uint64_t row)
{
    base_put_be64(key, (uint64_t)source << 32);
    base_put_be64(key + 4, row);
}

struct position_run {
    uint64_t seq, row;
    uint32_t source;
};

cn_status ld_seq(struct ld_state *st, uint64_t row, uint64_t *seq)
{
    if (st->n_positions == 1 || st->src_index != st->last_source || row != st->last_row + 1) {
        struct position_run run = {st->n_positions, row, st->src_index};
        CN_TRY(ld_vec_put(&st->positions, pc_array_size(&st->positions.arr), &run));
        st->last_source = st->src_index;
    }
    st->last_row = row;
    *seq = st->n_positions++;
    return CN_OK;
}

cn_status ld_position_at(struct ld_state *st, uint64_t seq, uint8_t key[12])
{
    uint64_t lo = 0, hi = pc_array_size(&st->positions.arr);
    if (!seq || seq >= st->n_positions || !hi) return CN_ERR_CORRUPT_TEMP;
    struct position_run run;
    while (lo + 1 < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        CN_TRY(ld_vec_get(&st->positions, mid, &run));
        if (run.seq > seq)
            hi = mid;
        else
            lo = mid;
    }
    CN_TRY(ld_vec_get(&st->positions, lo, &run));
    ld_position(key, run.source, run.row + (seq - run.seq));
    return CN_OK;
}

static cn_status sift_down(struct ld_vec *ids, uint64_t at, uint64_t n)
{
    uint64_t value;
    CN_TRY(ld_vec_get(ids, at, &value));
    while (at < n / 2) {
        uint64_t child = 2 * at + 1;
        uint64_t left, right;
        CN_TRY(ld_vec_get(ids, child, &left));
        if (child + 1 < n) {
            CN_TRY(ld_vec_get(ids, child + 1, &right));
            if (right > left) {
                child++;
                left = right;
            }
        }
        if (value >= left) break;
        CN_TRY(ld_vec_put(ids, at, &left));
        at = child;
    }
    return ld_vec_put(ids, at, &value);
}

cn_status ld_ids_sort(struct ld_vec *ids, uint64_t n)
{
    for (uint64_t at = n / 2; at-- > 0;) CN_TRY(sift_down(ids, at, n));
    for (uint64_t end = n; end > 1; end--) {
        uint64_t first, last;
        CN_TRY(ld_vec_get(ids, 0, &first));
        CN_TRY(ld_vec_get(ids, end - 1, &last));
        CN_TRY(ld_vec_put(ids, 0, &last));
        CN_TRY(ld_vec_put(ids, end - 1, &first));
        CN_TRY(sift_down(ids, 0, end - 1));
    }
    return CN_OK;
}

cn_status ld_count_at(struct ld_vec *v, uint64_t index)
{
    struct ld_count entry = {0};
    CN_TRY(ld_vec_get(v, index, &entry));
    entry.count++;
    return ld_vec_put(v, index, &entry);
}

cn_status ld_vec_open(struct ld_state *st, struct ld_vec *v, uint32_t elem)
{
    v->elem = elem;
    return pc_array_open(&v->arr, &st->exec->run, elem, PC_HINT_GROW);
}

cn_status ld_vec_get(struct ld_vec *v, uint64_t i, void *out)
{
    return pc_array_get(&v->arr, i, out);
}

cn_status ld_vec_read(struct ld_vec *v, uint64_t first, uint64_t n, void *dst)
{
    return pc_array_read_run(&v->arr, first, n, dst);
}

cn_status ld_vec_put(struct ld_vec *v, uint64_t i, const void *in)
{
    return pc_array_set(&v->arr, i, in);
}

void ld_vec_close(struct ld_vec *v)
{
    if (v->elem == 0) return;
    pc_array_close(&v->arr);
    v->elem = 0;
}

/* A cell of the batch, overflow columns included. The value may borrow its scratch until the next read into the same
 * slot: ld_cell uses slot 0 and ld_cell2 slot 1. */
cn_status ld_cell(struct ld_state *st, const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out)
{
    return exec_cell_read(st->exec, batch, col, row, (uint8_t *)st->cells.ptr + CELL_AT, out);
}

cn_status ld_cell2(struct ld_state *st, const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out)
{
    return exec_cell_read(st->exec, batch, col, row, (uint8_t *)st->cells.ptr + CELL2_AT, out);
}

cn_status ld_fail(struct ld_state *st, cn_status code, const char *message)
{
    base_error_set(st->exec->run.error, code, 0, message);
    return code;
}

static cn_status job_init(struct ld_state *st);

/* Opens all the tables of the job, then checks the spec. Reads no input. */
cn_status ld_job_open(struct ld_job *job, const struct ld_env *env, const struct ld_spec *spec)
{
    struct ld_state *st = state_of(job);
    memset(st, 0, sizeof *st);
    st->spec = *spec;
    st->exec = env->exec;
    return job_init(st);
}

/* The tables of a job whose spec and exec are set. The batch slab is taken here, unless a continuing batch brought its
 * own. */
static cn_status job_init(struct ld_state *st)
{
    // A pass that joins into a sorter needs more than a statement's smallest grant: before the vectors take the rest.
    mem_grant_fill(st->exec->run.runtime, st->exec->run.account, MEM_STATEMENT_MIN_SLABS + MEM_PARKED_FLOOR_SLABS);
    st->rej_sink = ld_reject_sink(st);
    CN_TRY(ld_vec_open(st, &st->keylabels, sizeof(struct ld_keylabel)));
    CN_TRY(ld_vec_open(st, &st->keytags, sizeof(uint8_t)));
    st->n_positions = 1; // Existing nodes sort at sequence zero.
    CN_TRY(ld_vec_open(st, &st->positions, sizeof(struct position_run)));
    CN_TRY(ld_vec_open(st, &st->labels, sizeof(struct ld_count)));
    CN_TRY(ld_vec_open(st, &st->props, sizeof(struct ld_prop)));
    CN_TRY(ld_vec_open(st, &st->cols, sizeof(struct ld_col)));
    CN_TRY(ld_vec_open(st, &st->src_labels, sizeof(uint64_t)));
    CN_TRY(ld_vec_open(st, &st->keycols, sizeof(uint32_t)));
    CN_TRY(ld_vec_open(st, &st->keycols2, sizeof(uint32_t)));
    CN_TRY(ld_vec_open(st, &st->labcols, sizeof(uint32_t)));
    CN_TRY(ld_vec_open(st, &st->name_ids, sizeof(uint64_t)));
    CN_TRY(ld_vec_open(st, &st->rcols, sizeof(struct ld_rcol)));
    CN_TRY(ld_vec_open(st, &st->rtypes, sizeof(struct ld_count)));
    CN_TRY(ld_vec_open(st, &st->rprops, sizeof(struct ld_count)));
    CN_TRY(ld_vec_open(st, &st->set_ids, sizeof(uint64_t)));
    CN_TRY(ld_vec_open(st, &st->label_ids, sizeof(uint64_t)));
    CN_TRY(ld_vec_open(st, &st->prop_ids, sizeof(uint64_t)));
    CN_TRY(ld_vec_open(st, &st->side, 1));
    CN_TRY(ld_vec_open(st, &st->tails, 1));
    CN_TRY(ld_vec_open(st, &st->kprops, sizeof(uint64_t)));
    CN_TRY(ld_vec_open(st, &st->kpidx, sizeof(uint64_t)));
    CN_TRY(ld_vec_open(st, &st->probes, 1));
    CN_TRY(ld_vec_open(st, &st->found, sizeof(uint64_t)));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->work));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->aux));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->cells));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->pay));
    if (st->batch.ptr == nullptr) CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->batch));
    st->rank_map = true;
    CN_TRY(ld_spec_check(st));
    st->rels_early = st->spec.missing == LD_MISSING_CREATE && st->n_rel_sources != 0;
    st->ends_early = st->rels_early;
    st->synthetic = ld_test_synthetic.n != 0;
    st->rank_map = st->rank_map && !st->synthetic && !st->rels_early && !st->spec.batch_rows && st->n_rel_sources != 0;
    // Secure a working set before large columns are streamed through the shared page cache.
    struct mem_stats stats;
    mem_stats_read(st->exec->run.runtime, &stats);
    st->parallel = stats.limit > 32 * 1024 * 1024 && !st->synthetic;
    if (st->rank_map && mem_grant_grow(st->exec->run.runtime, st->exec->run.account, 16)) st->rank_extra = 16;
    if (mem_grant_grow(st->exec->run.runtime, st->exec->run.account, 30)) st->merge_extra = 30;
    return CN_OK;
}

/* Whether the graph declares an index or a constraint at the snapshot. */
static cn_status graph_declares(struct txn *txn, uint64_t graph, bool *declared)
{
    struct store_cat_cursor cur = {0};
    struct cat_entry entry = {0};
    store_constraints_open(txn, graph, &cur);
    const cn_status status = store_constraints_next(txn, &cur, &entry);
    *declared = status == CN_OK;
    return status == CN_EOF ? CN_OK : status;
}

/* The open phase, in substeps: the state of the graph, the statement state, and the instance. A substep that waits
 * returns CN_WAIT and runs again. */
static cn_status open_phase(struct ld_state *st)
{
    struct txn *txn = st->exec->txn;
    if (st->sub == 0) {
        struct val_reader reader;
        struct base_src name;
        CN_TRY(ld_text_src(&st->exec->run, &st->spec.graph, &reader, &name));
        uint64_t old = 0;
        cn_status status = store_graph_resolve(txn, &name, &old);
        if (status == CN_OK) {
            const uint64_t zero[3] = {0, 0, 0};
            int64_t nodes = 0;
            CN_TRY(store_stat_read(txn, old, STAT_NODES, zero, &nodes));
            // The fast path builds no index and checks no constraint, so a graph that declares one takes the append
            // path.
            bool declared = false;
            if (nodes == 0) CN_TRY(graph_declares(txn, old, &declared));
            if (nodes != 0 || declared || st->spec.rowwise || st->n_quad_sources != 0) {
                st->append = true;
                // The node join reads only the existing nodes that the load's keys name: it needs the ends' keys too.
                st->rels_early = st->n_rel_sources != 0;
                st->instance = old;
                st->result.path = LD_PATH_APPEND;
                CN_TRY(ld_vec_open(st, &st->nmap, sizeof(uint64_t)));
            } else {
                st->old_instance = old;
            }
        } else if (status != CN_ERR_ENTITY_NOT_FOUND) {
            return status;
        } else if (st->n_quad_sources != 0) {
            // Quads are written through the store, which writes only into a graph that exists.
            return ld_fail(st, CN_ERR_ENTITY_NOT_FOUND, "an RDF load needs an existing graph: create the graph first");
        }
        st->sub = 1;
    }
    if (st->sub == 1) {
        // Every batch reads the declarations again: an index may have been created since the last one committed.
        CN_TRY(st->append ? store_search_register(txn, &st->exec->run, st->instance)
                          : store_stmt_open(txn, &st->exec->run));
        if (!st->append) txn_checkpoint_only(txn);
        st->sub = 2;
    }
    if (st->sub == 2) {
        if (!st->append) CN_TRY(txn_seq_take(txn, FMT_SEQ_CATALOG, 0, 1, &st->wait, &st->instance));
        st->sub = 3;
    }
    return CN_OK;
}

cn_status ld_bulk_step(struct ld_job *job, bool *done)
{
    struct ld_state *st = state_of(job);
    *done = false;
    if (st->exec == nullptr) return CN_ERR_MISUSE;
    for (;;) {
        if (st->exec->run.cancel != nullptr && atomic_load_explicit(st->exec->run.cancel, memory_order_acquire) != 0)
            return CN_ERR_CANCELLED;
        cn_status status = CN_OK;
        switch (st->phase) {
        case LD_PH_OPEN: status = open_phase(st); break;
        case LD_PH_PARSE: status = ld_pass_parse(st); break;
        case LD_PH_NAMES_LABEL: status = ld_pass_names(st, FMT_NAME_LABEL); break;
        case LD_PH_NODE_JOIN: status = ld_pass_node_join(st); break;
        case LD_PH_NODE_IDS: status = ld_pass_node_ids(st); break;
        case LD_PH_NODE_BUILD: status = st->append ? ld_append_nodes(st) : ld_pass_node_build(st); break;
        case LD_PH_SORT_PROPS: status = ld_pass_sort_props(st); break;
        case LD_PH_BUILD_PROPS: status = st->append ? ld_append_props(st) : ld_pass_build_props(st); break;
        case LD_PH_SORT_LABELS: status = ld_pass_sort_labels(st); break;
        case LD_PH_BUILD_LABELS: status = ld_pass_build_labels(st); break;
        case LD_PH_REL_PARSE: status = st->synthetic ? ld_synthetic_begin(st) : ld_pass_rel_parse(st); break;
        case LD_PH_NAMES_TYPE: status = ld_pass_names(st, FMT_NAME_RTYPE); break;
        case LD_PH_KEYMAP: status = ld_pass_keymap(st); break;
        case LD_PH_REL_JOIN: status = ld_pass_rel_join(st); break;
        case LD_PH_REL_SORT_SRC: status = ld_pass_rel_sort_src(st); break;
        case LD_PH_REL_MERGE_SRC: status = ld_pass_rel_merge_src(st); break;
        case LD_PH_REL_SORT_DST: status = ld_pass_rel_sort_dst(st); break;
        case LD_PH_REL_MERGE_DST: status = ld_pass_rel_merge_dst(st); break;
        case LD_PH_REL_SORT_ORDER: status = ld_pass_rel_sort_order(st); break;
        case LD_PH_REL_BUILD_OUT: status = st->append ? ld_append_rels(st) : ld_pass_rel_build_out(st); break;
        case LD_PH_REL_SORT_EPROPS: status = ld_pass_rel_sort_eprops(st); break;
        case LD_PH_REL_BUILD_EPROPS: status = st->append ? ld_append_eprops(st) : ld_pass_rel_build_eprops(st); break;
        case LD_PH_REL_SORT_IN: status = ld_pass_rel_sort_in(st); break;
        case LD_PH_REL_BUILD_IN: status = ld_pass_rel_build_in(st); break;
        case LD_PH_REL_SORT_RTYPE: status = ld_pass_rel_sort_rtype(st); break;
        case LD_PH_REL_BUILD_RTYPE: status = ld_pass_rel_build_rtype(st); break;
        case LD_PH_STATS: status = ld_pass_stats(st); break;
        case LD_PH_QUADS: status = ld_pass_quads(st); break;
        case LD_PH_REJECTS: status = ld_pass_rejects(st); break;
        case LD_PH_PUBLISH: status = ld_pass_publish(st); break;
        case LD_PH_DONE:
            if (st->append) {
                if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
                status = store_index_flush(st->exec->txn, &st->wst, &st->wait, &st->exec->run);
                st->wait_armed = status == CN_WAIT;
            }
            *done = status == CN_OK;
            return status;
        default: return CN_ERR_INTERNAL;
        }
        if (status == CN_WAIT) return CN_WAIT;
        CN_TRY(status);
        const uint8_t ended = st->phase++;
        st->sub = 0;
        // Append mode: the store maintains the labels, as it does the reverse and type entries and the statistics.
        if (st->append && st->phase == LD_PH_SORT_LABELS) st->phase = LD_PH_REL_PARSE;
        // The key map's grant beyond its slabs, left by a staged prefix it took, goes to the sorts.
        if (ended == LD_PH_PARSE && st->rank_extra > st->km_slabs) {
            st->merge_extra += st->rank_extra - (uint32_t)st->km_slabs;
            st->rank_extra = (uint32_t)st->km_slabs;
        }
        // Reserve run space only once the node values have been released.
        if (ended == LD_PH_BUILD_LABELS && st->rank_map) {
            struct run_ctx *run = &st->exec->run;
            struct mem_stats stats;
            mem_stats_read(run->runtime, &stats);
            uint64_t reserve = stats.limit / (8 * MEM_SLAB_BYTES);
            if (reserve > 3 * SORT_RUN_SLABS_MAX) reserve = 3 * SORT_RUN_SLABS_MAX;
            if (reserve > st->merge_extra &&
                mem_grant_grow(run->runtime, run->account, (uint32_t)reserve - st->merge_extra))
                st->merge_extra = (uint32_t)reserve;
        }
        // Relationships read early: the relationship rows and their type names come before the node ids, so the ends
        // are known at the node join; after the node passes the relationship passes go on at the key map.
        if (st->rels_early) {
            if (ended == LD_PH_REL_PARSE) st->rels_parsed = true;
            if (ended == LD_PH_NAMES_LABEL && !st->cut)
                st->phase = LD_PH_REL_PARSE;
            else if (ended == LD_PH_NAMES_TYPE)
                st->phase = LD_PH_NODE_JOIN;
            else if (st->phase == LD_PH_REL_PARSE)
                st->phase = st->rels_parsed ? LD_PH_KEYMAP : LD_PH_STATS;
        }
        if (ended == LD_PH_REL_PARSE && st->keymap_used) st->phase = LD_PH_REL_SORT_ORDER;
        // The relationship ends were resolved in the key map: the source and target sorts and merges are not needed.
        if (st->phase == LD_PH_REL_SORT_SRC && st->keymap_used) st->phase = LD_PH_REL_SORT_ORDER;
        // There is no relationship source, or no relationship, so the passes that only build relationship trees are
        // skipped.
        if (st->phase == LD_PH_REL_PARSE && (st->n_rel_sources == 0 || st->cut) && !st->synthetic)
            st->phase = LD_PH_STATS;
        // Synthetic relationships come as the sorted runs, so their parse, joins and sorts are not needed.
        if (st->synthetic && ended == LD_PH_REL_PARSE) st->phase = LD_PH_REL_BUILD_OUT;
        if (st->synthetic && (st->phase == LD_PH_REL_SORT_IN || st->phase == LD_PH_REL_SORT_RTYPE)) st->phase++;
        if (st->phase == LD_PH_REL_BUILD_OUT && st->n_rels == 0) st->phase = LD_PH_STATS;
        if (st->phase == LD_PH_REL_SORT_IN && st->reuse_edges) st->phase = LD_PH_STATS;
        // Append mode ends after the relationship properties, the quads and the rejects. The commit of the statement
        // publishes the load.
        if (st->append && st->phase >= LD_PH_REL_SORT_IN && st->phase < LD_PH_QUADS) {
            st->result.rows_read = st->rows_read;
            st->result.rels_loaded = st->n_rels;
            st->phase = LD_PH_QUADS;
        }
        if (st->append && st->phase == LD_PH_PUBLISH) st->phase = LD_PH_DONE;
        // A commit that changed the graph would make the publish fail, so it fails the load at the next pass instead.
        if (st->old_instance != 0 && st->phase < LD_PH_PUBLISH) {
            bool changed = false;
            CN_TRY(store_graph_changed(st->exec->txn, st->old_instance, &changed));
            if (changed) return ld_fail(st, CN_ERR_CONFLICT, "the graph changed after the load began");
        }
    }
}

struct sch_wait_desc *ld_job_wait(struct ld_job *job)
{
    return &state_of(job)->wait;
}

void ld_job_result(const struct ld_job *job, struct ld_result *out)
{
    const struct ld_state *st = (const struct ld_state *)(const void *)job->state;
    *out = st->result;
    // The rows that the readers rejected were read but never emitted, and the same goes for the relationships with a
    // missing end.
    out->rows_read = st->rows_read + st->reader_rejects;
    out->rows_rejected = st->reader_rejects + st->missed;
}

/* Frees what the job holds; keep_input leaves open the source being read, its reader and its batch. */
static void job_release(struct ld_state *st, bool keep_input)
{
    struct run_ctx *run = &st->exec->run;
    for (uint32_t r = 0; r < 2; r++) ld_reader_close(st, r);
    ld_keymap_release(st);
    if (st->sorter_open) ld_sort_close(st);
    ld_runs_close(st);
    if (st->build_open) {
        struct sch_wait_desc wait = {0};
        (void)store_tree_build_abort(&st->build, &wait);
    }
    if (st->lob_held) lob_drop_temp(run, (const lob_loc *)(const void *)st->lob.u.raw);
    for (uint32_t i = 0; i < LD_S_COUNT; i++)
        if (st->stream_open[i]) ld_stream_drop(st, i);
    if (!keep_input) {
        ld_source_close(st);
        if (st->carry.ptr != nullptr) mem_slab_put(run->runtime, run->account, st->carry);
    }
    if (st->work.ptr != nullptr) mem_slab_put(run->runtime, run->account, st->work);
    if (st->aux.ptr != nullptr) mem_slab_put(run->runtime, run->account, st->aux);
    if (st->cells.ptr != nullptr) mem_slab_put(run->runtime, run->account, st->cells);
    if (st->pay.ptr != nullptr) mem_slab_put(run->runtime, run->account, st->pay);
    if (st->batch.ptr != nullptr) mem_slab_put(run->runtime, run->account, st->batch);
    // A continuing batch takes over the key declarations (ld_job_next).
    if (!keep_input) {
        ld_vec_close(&st->keylabels);
        ld_vec_close(&st->keytags);
        ld_vec_close(&st->kprops);
    }
    ld_vec_close(&st->positions);
    ld_vec_close(&st->labels);
    ld_vec_close(&st->props);
    ld_vec_close(&st->cols);
    ld_vec_close(&st->src_labels);
    ld_vec_close(&st->keycols);
    ld_vec_close(&st->keycols2);
    ld_vec_close(&st->labcols);
    ld_vec_close(&st->name_ids);
    ld_vec_close(&st->rcols);
    ld_vec_close(&st->rtypes);
    ld_vec_close(&st->rprops);
    ld_vec_close(&st->set_ids);
    ld_vec_close(&st->label_ids);
    ld_vec_close(&st->prop_ids);
    ld_vec_close(&st->side);
    ld_vec_close(&st->tails);
    ld_vec_close(&st->kpidx);
    ld_vec_close(&st->probes);
    ld_vec_close(&st->found);
    ld_vec_close(&st->nmap);
    if (st->merge_extra) (void)mem_grant_shrink(run->runtime, run->account, st->merge_extra);
}

void ld_job_close(struct ld_job *job)
{
    struct ld_state *st = state_of(job);
    if (st->exec == nullptr) return;
    job_release(st, false);
    const struct ld_result result = st->result;
    memset(st, 0, sizeof *st);
    st->result = result;
}

cn_status ld_batch_cut(struct ld_state *st, uint8_t stream)
{
    mem_slab fresh = {0};
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &fresh));
    st->carry = st->batch;
    st->batch = fresh;
    st->cut = true;
    st->resume = st->phase == LD_PH_PARSE ? LD_NODES : LD_RELS;
    return ld_stream_seal(st, stream);
}

cn_status ld_batch_resume(struct ld_state *st, uint8_t kind)
{
    st->resume = 0;
    mem_slab_put(st->exec->run.runtime, st->exec->run.account, st->batch);
    st->batch = st->carry;
    st->carry = (mem_slab){0};
    return kind == LD_NODES ? ld_node_source_begin(st, st->src_index) : ld_rel_source_begin(st, st->src_index);
}

bool ld_job_more(const struct ld_job *job)
{
    return ((const struct ld_state *)(const void *)job->state)->cut;
}

/* The declarations of the key labels and the key column tags from the earlier batches, because the node sources that
 * made them may have no row left. The spec gives the key labels and the places of their tags in the same order for
 * every batch. */
static cn_status keys_take(struct ld_state *st, struct ld_state *old)
{
    for (uint64_t r = 0; r < st->n_keylabels; r++) {
        struct ld_keylabel was = {0}, kl = {0};
        CN_TRY(ld_vec_get(&old->keylabels, r, &was));
        CN_TRY(ld_vec_get(&st->keylabels, r, &kl));
        kl.node_source = was.node_source;
        kl.props_at = was.props_at;
        kl.props_n = was.props_n;
        CN_TRY(ld_vec_put(&st->keylabels, r, &kl));
    }
    const struct ld_vec kprops = st->kprops, keytags = st->keytags;
    st->kprops = old->kprops;
    st->n_kprops = old->n_kprops;
    st->keytags = old->keytags;
    st->n_keytags = old->n_keytags;
    old->kprops = kprops;
    old->keytags = keytags;
    return CN_OK;
}

cn_status ld_job_next(struct ld_job *job)
{
    struct ld_state *st = state_of(job);
    struct run_ctx *run = &st->exec->run;
    mem_slab keep = {0};
    CN_TRY(mem_slab_get(run->runtime, run->account, &keep));
    static_assert(sizeof(struct ld_state) <= MEM_SLAB_BYTES);
    struct ld_state *old = keep.ptr;
    memcpy(old, st, sizeof *st);
    job_release(st, true);
    memset(st, 0, sizeof *st);
    st->spec = old->spec;
    st->exec = old->exec;
    // The reader keeps pointers to the source and its options, which stay at the same place in the state.
    st->src = old->src;
    st->src_index = old->src_index;
    st->cur_source = old->cur_source;
    st->file = old->file;
    st->source = old->source;
    st->reader = old->reader;
    st->ropts = old->ropts;
    st->carry = old->carry;
    st->batch_row = old->batch_row;
    st->batch_rows = old->batch_rows;
    st->source_open = old->source_open;
    st->file_open = old->file_open;
    st->reader_open = old->reader_open;
    st->resume = old->resume;
    // Rejects of batches before count against limit.
    const uint64_t rejected = old->reader_rejects + old->missed;
    if (st->spec.reject_limit != UINT64_MAX)
        st->spec.reject_limit = rejected < st->spec.reject_limit ? st->spec.reject_limit - rejected : 0;
    if (st->reader_open) {
        struct io_counts counts = {0};
        io_reader_counts(&st->reader, &counts);
        st->rej_before = counts.rows_rejected;
    }
    cn_status status = job_init(st);
    if (status == CN_OK) status = keys_take(st, old);
    ld_vec_close(&old->keylabels);
    ld_vec_close(&old->keytags);
    ld_vec_close(&old->kprops);
    mem_slab_put(run->runtime, run->account, keep);
    return status;
}
