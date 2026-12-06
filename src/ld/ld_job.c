/* The bulk loader's job: the open, the phase driver, the table accessors and the close. Each pass is in its own file. */
#include <string.h>

#include "ld_internal.h"

static struct ld_state *state_of(struct ld_job *job)
{
    return (struct ld_state *)(void *)job->state;
}

uint64_t ld_seq(uint32_t source, uint64_t row)
{
    return (uint64_t)source << 48 | row;
}

uint64_t get_u64le(const uint8_t *at)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++)
        value |= (uint64_t)at[i] << (8 * i);
    return value;
}

uint32_t get_u32le(const uint8_t *at)
{
    return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

void put_u64le(uint8_t *at, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++)
        at[i] = (uint8_t)(value >> (8 * i));
}

void put_u64be(uint8_t *at, uint64_t value)
{
    for (uint32_t i = 0; i < 8; i++)
        at[i] = (uint8_t)(value >> (56 - 8 * i));
}

void put_u32le(uint8_t *at, uint32_t value)
{
    for (uint32_t i = 0; i < 4; i++)
        at[i] = (uint8_t)(value >> (8 * i));
}

uint64_t *ld_ids(struct ld_state *st)
{
    return st->aux.ptr;
}

cn_status ld_set_read(struct ld_state *st, uint64_t n)
{
    return pc_array_read_run(&st->set_ids.arr, 0, n, st->aux.ptr);
}

static void sift_down(uint64_t *ids, uint64_t at, uint64_t n)
{
    for (;;) {
        uint64_t child = 2 * at + 1;
        if (child >= n)
            return;
        if (child + 1 < n && ids[child + 1] > ids[child])
            child++;
        if (ids[at] >= ids[child])
            return;
        const uint64_t tmp = ids[at];
        ids[at] = ids[child];
        ids[child] = tmp;
        at = child;
    }
}

void ld_ids_sort(uint64_t *ids, uint64_t n)
{
    for (uint64_t at = n / 2; at-- > 0;)
        sift_down(ids, at, n);
    for (uint64_t end = n; end > 1; end--) {
        const uint64_t tmp = ids[0];
        ids[0] = ids[end - 1];
        ids[end - 1] = tmp;
        sift_down(ids, 0, end - 1);
    }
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
    return pc_array_open(&v->arr, &st->exec->run, elem, 0);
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
    if (v->elem == 0)
        return;
    pc_array_close(&v->arr);
    v->elem = 0;
}

/* A cell of the batch, overflow columns included. The value may borrow its scratch until the next read into the same slot:
 * ld_cell uses slot 0 and ld_cell2 slot 1. */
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

/* Opens every table of the job, then checks the spec. Reads no input. */
cn_status ld_job_open(struct ld_job *job, const struct ld_env *env, const struct ld_spec *spec,
                      const _Atomic(uint32_t) *cancel, struct base_error *err)
{
    (void)cancel;
    (void)err;
    struct ld_state *st = state_of(job);
    memset(st, 0, sizeof *st);
    st->spec = *spec;
    st->exec = env->exec;
    st->rej_sink = ld_reject_sink(st);
    CN_TRY(ld_vec_open(st, &st->keylabels, sizeof(struct ld_keylabel)));
    CN_TRY(ld_vec_open(st, &st->keytags, sizeof(uint8_t)));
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
    CN_TRY(ld_vec_open(st, &st->kprops, sizeof(uint64_t)));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->work));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->aux));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->cells));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->pay));
    CN_TRY(mem_slab_get(st->exec->run.runtime, st->exec->run.account, &st->batch));
    st->batch_open = true;
    return ld_spec_check(st);
}

/* The open phase, in sub steps: the graph's state, the statement state, the instance. A sub step that waits returns
 * CN_WAIT and runs again. */
static cn_status open_phase(struct ld_state *st)
{
    struct txn *txn = st->exec->txn;
    if (st->sub == 0) {
        const struct base_src name = base_src_slice(&st->spec.graph);
        uint64_t old = 0;
        cn_status status = store_graph_resolve(txn, &name, &old);
        if (status == CN_OK) {
            const uint64_t zero[3] = {0, 0, 0};
            int64_t nodes = 0;
            CN_TRY(store_stat_read(txn, old, STAT_NODES, zero, &nodes));
            if (nodes != 0 || st->spec.rowwise) {
                st->append = true;
                st->instance = old;
                st->result.path = LD_PATH_APPEND;
                CN_TRY(ld_vec_open(st, &st->nmap, sizeof(uint64_t)));
            }
        } else if (status != CN_ERR_ENTITY_NOT_FOUND) {
            return status;
        }
        st->sub = 1;
    }
    if (st->sub == 1) {
        CN_TRY(store_stmt_open(txn, &st->exec->run));
        st->stmt_open = true;
        st->sub = 2;
    }
    if (st->sub == 2) {
        if (!st->append)
            CN_TRY(txn_seq_take(txn, FMT_SEQ_CATALOG, 0, 1, &st->wait, &st->instance));
        st->sub = 3;
    }
    return CN_OK;
}

cn_status ld_bulk_step(struct ld_job *job, bool *done)
{
    struct ld_state *st = state_of(job);
    *done = false;
    if (st->exec == nullptr)
        return CN_ERR_MISUSE;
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
        case LD_PH_REL_PARSE: status = ld_pass_rel_parse(st); break;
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
        case LD_PH_REL_STREAMS: status = ld_pass_rel_streams(st); break;
        case LD_PH_REL_SORT_IN: status = ld_pass_rel_sort_in(st); break;
        case LD_PH_REL_BUILD_IN: status = ld_pass_rel_build_in(st); break;
        case LD_PH_REL_SORT_RTYPE: status = ld_pass_rel_sort_rtype(st); break;
        case LD_PH_REL_BUILD_RTYPE: status = ld_pass_rel_build_rtype(st); break;
        case LD_PH_STATS: status = ld_pass_stats(st); break;
        case LD_PH_REJECTS: status = ld_pass_rejects(st); break;
        case LD_PH_PUBLISH: status = ld_pass_publish(st); break;
        case LD_PH_DONE:
            *done = true;
            return CN_OK;
        default: return CN_ERR_INTERNAL;
        }
        if (status == CN_WAIT)
            return CN_WAIT;
        CN_TRY(status);
        st->phase++;
        st->sub = 0;
        // Append mode: the labels are the store's, as the reverse and type entries and the statistics are.
        if (st->append && st->phase == LD_PH_SORT_LABELS)
            st->phase = LD_PH_REL_PARSE;
        // The relationship ends were resolved in the key map: the source and target sorts and merges are not needed.
        if (st->phase == LD_PH_REL_SORT_SRC && st->keymap_used)
            st->phase = LD_PH_REL_SORT_ORDER;
        // No relationship source, or no relationship: the passes that only build relationship trees are skipped.
        if (st->phase == LD_PH_REL_PARSE && st->n_rel_sources == 0)
            st->phase = LD_PH_STATS;
        if (st->phase == LD_PH_REL_BUILD_OUT && st->n_rels == 0)
            st->phase = LD_PH_STATS;
        // Append mode ends after the relationship properties, and after the rejects: the commit of the statement publishes
        // the load.
        if (st->append && st->phase >= LD_PH_REL_STREAMS && st->phase < LD_PH_REJECTS) {
            st->result.rows_read = st->rows_read;
            st->result.rels_loaded = st->n_rels;
            st->phase = LD_PH_REJECTS;
        }
        if (st->append && st->phase == LD_PH_PUBLISH)
            st->phase = LD_PH_DONE;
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
    // The rows the readers rejected were read but never emitted, and so are the relationships with a missing end.
    out->rows_read = st->rows_read + st->reader_rejects;
    out->rows_rejected = st->reader_rejects + st->missed;
}

void ld_job_close(struct ld_job *job)
{
    struct ld_state *st = state_of(job);
    if (st->exec == nullptr)
        return;
    struct run_ctx *run = &st->exec->run;
    for (uint32_t r = 0; r < 2; r++)
        ld_reader_close(st, r);
    ld_keymap_release(st);
    if (st->sorter_open)
        ld_sort_close(st);
    if (st->build_open) {
        struct sch_wait_desc wait = {0};
        (void)store_tree_build_abort(&st->build, &wait);
    }
    if (st->lob_held)
        lob_drop_temp(run, (const lob_loc *)(const void *)st->lob.u.raw);
    for (uint32_t i = 0; i < LD_S_COUNT; i++)
        if (st->stream_open[i])
            ld_stream_drop(st, i);
    ld_source_close(st);
    if (st->work.ptr != nullptr)
        mem_slab_put(run->runtime, run->account, st->work);
    if (st->aux.ptr != nullptr)
        mem_slab_put(run->runtime, run->account, st->aux);
    if (st->cells.ptr != nullptr)
        mem_slab_put(run->runtime, run->account, st->cells);
    if (st->pay.ptr != nullptr)
        mem_slab_put(run->runtime, run->account, st->pay);
    if (st->batch.ptr != nullptr)
        mem_slab_put(run->runtime, run->account, st->batch);
    ld_vec_close(&st->keylabels);
    ld_vec_close(&st->keytags);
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
    ld_vec_close(&st->kprops);
    ld_vec_close(&st->nmap);
    const struct ld_result result = st->result;
    memset(st, 0, sizeof *st);
    st->result = result;
}
