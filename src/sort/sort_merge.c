/* Run lists on disk, merge inputs, the group merges of a pass, and the final stream that sort_next reads. Cleanup
 * (sort_close) reads and drops through a context that never writes the statement's error object. */
#include "sort_internal.h"

#include <string.h>

/* The context for cleanup reads: the statement's, with no error object, so cleanup never writes it. */
struct run_ctx *sort_quiet_ctx(struct sort_state *sst)
{
    if (!sst->closing) return sst->ctx;
    struct run_ctx *quiet = &sort_work_of(sst)->quiet;
    *quiet = *sst->ctx;
    quiet->error = nullptr;
    return quiet;
}

struct base_error *sort_err_sink(struct sort_state *sst)
{
    return sst->closing ? nullptr : sst->ctx->error;
}

static uint64_t desc_records(const uint8_t *desc)
{
    uint64_t n = 0;
    memcpy(&n, desc + TMP_SAVED_BYTES, 8);
    return n;
}

cn_status sort_list_push(struct sort_state *sst, uint32_t which, const uint8_t *desc)
{
    struct sort_work *work = sort_work_of(sst);
    struct sort_list *lst = &work->lists[which];
    memcpy(work->wbuf + SORT_SEG_HEAD + (size_t)lst->pend * SORT_DESC_BYTES, desc, SORT_DESC_BYTES);
    lst->pend++;
    lst->runs++;
    if (lst->pend == SORT_SEG_RUNS_MAX) return sort_list_flush(sst, which);
    return CN_OK;
}

/* Writes the pending descriptors as one segment: the previous head, the count, then the descriptors. */
cn_status sort_list_flush(struct sort_state *sst, uint32_t which)
{
    struct sort_work *work = sort_work_of(sst);
    struct sort_list *lst = &work->lists[which];
    if (lst->pend == 0) return CN_OK;
    work->wbuf[0] = lst->has_head;
    if (lst->has_head) {
        memcpy(work->wbuf + 1, lst->head, SORT_DESC_BYTES);
    } else {
        memset(work->wbuf + 1, 0, SORT_DESC_BYTES);
    }
    uint32_t count = lst->pend;
    for (uint32_t idx = 0; idx < 4; idx++) work->wbuf[113 + idx] = (uint8_t)(count >> (8 * idx));
    uint32_t total = SORT_SEG_HEAD + count * SORT_DESC_BYTES;
    cn_status status = tmp_stream_create(sst->ctx, TMP_FORWARD, &work->seg_stream);
    if (status == CN_OK) status = tmp_stream_append(&work->seg_stream, (cn_slice){work->wbuf, total});
    if (status == CN_OK) status = tmp_stream_seal(&work->seg_stream);
    if (status != CN_OK) {
        tmp_stream_drop(&work->seg_stream);
        return sort_fail(sst, status);
    }
    uint8_t desc[SORT_DESC_BYTES];
    tmp_stream_save(&work->seg_stream, desc);
    memcpy(desc + TMP_SAVED_BYTES, &(uint64_t){count}, 8);
    memcpy(lst->head, desc, SORT_DESC_BYTES);
    lst->has_head = true;
    lst->pend = 0;
    return CN_OK;
}

/* Loads the next segment of the list into the read buffer and moves the head to its predecessor. */
static cn_status sort_segment_load(struct sort_state *sst, uint32_t which)
{
    struct sort_work *work = sort_work_of(sst);
    struct sort_list *lst = &work->lists[which];
    if (!lst->has_head) return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
    uint64_t count = desc_records(lst->head);
    if (count == 0 || count > SORT_SEG_RUNS_MAX) {
        base_error_set(sort_quiet_ctx(sst)->error, CN_ERR_CORRUPT_TEMP, 0, "sort run list segment has a bad count");
        return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
    }
    /* A segment that fails to load or read is forgotten, not retried: its extents stay counted as used (D11), so no
     * later cleanup drops them a second time. */
    cn_status status = tmp_stream_load(sort_quiet_ctx(sst), lst->head, &work->seg_stream);
    if (status != CN_OK) {
        lst->has_head = false;
        return sort_fail(sst, status);
    }
    status = tmp_reader_open(&work->seg_stream, &work->seg_reader);
    if (status != CN_OK) {
        lst->has_head = false;
        return sort_fail(sst, status);
    }
    uint32_t total = SORT_SEG_HEAD + (uint32_t)count * SORT_DESC_BYTES;
    status = sort_read_exact(sst, &work->seg_reader, work->rbuf, total);
    tmp_reader_close(&work->seg_reader);
    if (status != CN_OK) {
        lst->has_head = false;
        return status;
    }
    tmp_stream_drop(&work->seg_stream);
    uint8_t flag = work->rbuf[0];
    uint64_t stored = 0;
    stored = (uint64_t)work->rbuf[113] | (uint64_t)work->rbuf[114] << 8 | (uint64_t)work->rbuf[115] << 16 |
             (uint64_t)work->rbuf[116] << 24;
    bool prev_zero = true;
    for (uint32_t idx = 0; idx < SORT_DESC_BYTES; idx++) prev_zero = prev_zero && work->rbuf[1 + idx] == 0;
    if (flag > 1 || stored != count || (flag == 0 && !prev_zero)) {
        lst->has_head = false;
        base_error_set(sort_err_sink(sst), CN_ERR_CORRUPT_TEMP, 0, "sort run list segment does not decode");
        return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
    }
    memcpy(lst->head, work->rbuf + 1, SORT_DESC_BYTES);
    lst->has_head = flag == 1;
    lst->read_pos = 0;
    lst->read_count = (uint32_t)count;
    return CN_OK;
}

cn_status sort_list_pop(struct sort_state *sst, uint32_t which, uint8_t *desc, bool *got)
{
    struct sort_work *work = sort_work_of(sst);
    struct sort_list *lst = &work->lists[which];
    *got = false;
    if (lst->runs == 0) return CN_OK;
    if (lst->read_pos == lst->read_count) CN_TRY(sort_segment_load(sst, which));
    memcpy(desc, work->rbuf + SORT_SEG_HEAD + (size_t)lst->read_pos * SORT_DESC_BYTES, SORT_DESC_BYTES);
    lst->read_pos++;
    lst->runs--;
    *got = true;
    return CN_OK;
}

/* Drops the run a descriptor names. Its loads never write the statement's error object. */
void sort_segment_drop_runs(struct sort_state *sst, const uint8_t *desc)
{
    struct sort_work *work = sort_work_of(sst);
    if (tmp_stream_load(sort_quiet_ctx(sst), desc, &work->seg_stream) == CN_OK) tmp_stream_drop(&work->seg_stream);
}

/* Frees every run the list names, pending or in segments; a segment that cannot be read keeps its runs counted used. */
void sort_list_free(struct sort_state *sst, uint32_t which)
{
    struct sort_work *work = sort_work_of(sst);
    struct sort_list *lst = &work->lists[which];
    for (uint32_t idx = 0; idx < lst->pend; idx++)
        sort_segment_drop_runs(sst, work->wbuf + SORT_SEG_HEAD + (size_t)idx * SORT_DESC_BYTES);
    for (uint32_t idx = lst->read_pos; idx < lst->read_count; idx++)
        sort_segment_drop_runs(sst, work->rbuf + SORT_SEG_HEAD + (size_t)idx * SORT_DESC_BYTES);
    lst->pend = 0;
    lst->read_pos = 0;
    lst->read_count = 0;
    while (lst->has_head) {
        if (sort_segment_load(sst, which) != CN_OK) break;
        for (uint32_t idx = 0; idx < lst->read_count; idx++)
            sort_segment_drop_runs(sst, work->rbuf + SORT_SEG_HEAD + (size_t)idx * SORT_DESC_BYTES);
        lst->read_pos = 0;
        lst->read_count = 0;
    }
    lst->has_head = false;
    lst->runs = 0;
}

/* Opens input i over its descriptor: its stream, its reader, and its first head. */
cn_status sort_input_open(struct sort_state *sst, uint32_t idx)
{
    struct sort_input *input = &sort_work_of(sst)->inputs[idx];
    uint64_t records = desc_records(input->desc);
    cn_status status = tmp_stream_load(sst->ctx, input->desc, &input->stream);
    if (status != CN_OK) return sort_fail(sst, status);
    status = tmp_reader_open(&input->stream, &input->reader);
    if (status != CN_OK) {
        tmp_stream_drop(&input->stream);
        return sort_fail(sst, status);
    }
    input->open = true;
    input->parked = false;
    input->left = records;
    input->has_head = false;
    if (records == 0) return CN_OK;
    status = sort_read_head(sst, &input->reader, &input->key_len, &input->payload_len, &input->seq, input->key);
    if (status != CN_OK) {
        sort_input_close(sst, idx);
        return status;
    }
    input->has_head = true;
    return CN_OK;
}

void sort_input_close(struct sort_state *sst, uint32_t idx)
{
    struct sort_input *input = &sort_work_of(sst)->inputs[idx];
    if (!input->open) return;
    tmp_reader_close(&input->reader);
    tmp_stream_drop(&input->stream);
    input->open = false;
    input->has_head = false;
}

/* Takes the least head among the open inputs and sends its record to the pipeline; the payload is consumed there. */
cn_status sort_pull_one(struct sort_state *sst, struct tmp_stream *out, bool *pulled)
{
    struct sort_work *work = sort_work_of(sst);
    *pulled = false;
    int32_t best = -1;
    for (uint32_t idx = 0; idx < sst->n_inputs; idx++) {
        const struct sort_input *input = &work->inputs[idx];
        if (!input->has_head) continue;
        if (best < 0) {
            best = (int32_t)idx;
            continue;
        }
        const struct sort_input *key_b = &work->inputs[best];
        if (sort_compare(sst, input->key, input->key_len, input->seq, key_b->key, key_b->key_len, key_b->seq) < 0)
            best = (int32_t)idx;
    }
    if (best < 0) return sst->error;
    CN_TRY(sort_cancel_check(sst));
    struct sort_input *input = &work->inputs[best];
    CN_TRY(sort_push(sst, out, input->key, input->key_len, input->seq,
                     (struct sort_src){.reader = &input->reader, .len = input->payload_len}));
    input->left--;
    if (input->left > 0) {
        CN_TRY(sort_read_head(sst, &input->reader, &input->key_len, &input->payload_len, &input->seq, input->key));
    } else {
        input->has_head = false;
    }
    *pulled = true;
    return CN_OK;
}

/* Pops count descriptors of the read list into the group buffer and opens an input over each. */
cn_status sort_group_pop(struct sort_state *sst, uint32_t count)
{
    struct sort_work *work = sort_work_of(sst);
    /* Runs popped but not yet opened are dropped when a pop or an open fails, so none is left counted as used. */
    for (uint32_t idx = 0; idx < count; idx++) {
        bool got = false;
        cn_status status = sort_list_pop(sst, sst->cur, work->inputs[idx].desc, &got);
        if (status != CN_OK) {
            for (uint32_t jdx = 0; jdx < idx; jdx++) sort_segment_drop_runs(sst, work->inputs[jdx].desc);
            return status;
        }
        CN_ASSERT(got);
    }
    sst->n_inputs = count;
    for (uint32_t idx = 0; idx < count; idx++) {
        cn_status status = sort_input_open(sst, idx);
        if (status != CN_OK) {
            for (uint32_t jdx = idx + 1; jdx < count; jdx++) sort_segment_drop_runs(sst, work->inputs[jdx].desc);
            return status;
        }
    }
    return CN_OK;
}

/* Starts a group of the current list's next runs into a new run on the other list. */
static cn_status sort_group_begin(struct sort_state *sst, uint32_t count)
{
    struct sort_work *work = sort_work_of(sst);
    CN_TRY(sort_group_pop(sst, count));
    CN_TRY(sort_fail(sst, tmp_stream_create(sst->ctx, TMP_FORWARD, &work->out_stream)));
    sst->out_open = true;
    sst->emitted = 0;
    sst->has_last = false;
    sst->has_pend = false;
    sst->group_open = true;
    return CN_OK;
}

/* One bounded step of a group: up to 256 records, then the group's output is sealed into the other list. */
cn_status sort_group_step(struct sort_state *sst, bool *done)
{
    struct sort_work *work = sort_work_of(sst);
    *done = false;
    bool more = true;
    for (uint32_t pos = 0; pos < 256 && more && sst->emitted < sst->spec.limit; pos++)
        CN_TRY(sort_pull_one(sst, &work->out_stream, &more));
    if (more && sst->emitted < sst->spec.limit) return CN_OK;
    CN_TRY(sort_flush_pending(sst, &work->out_stream));
    CN_TRY(sort_fail(sst, tmp_stream_seal(&work->out_stream)));
    uint8_t desc[SORT_DESC_BYTES];
    tmp_stream_save(&work->out_stream, desc);
    sst->out_open = false;
    memcpy(desc + TMP_SAVED_BYTES, &sst->emitted, 8);
    for (uint32_t idx = 0; idx < sst->n_inputs; idx++) sort_input_close(sst, idx);
    sst->n_inputs = 0;
    sst->group_open = false;
    *done = true;
    return sort_list_push(sst, 1 - sst->cur, desc);
}

static cn_status sort_ready(struct sort_state *sst, bool *ready)
{
    if (sst->out_slab.ptr == nullptr) CN_TRY(sort_slab_take(sst, &sst->out_slab));
    sst->emitted = 0;
    sst->has_last = false;
    sst->has_pend = false;
    sst->phase = SORT_PH_READY;
    sst->mem_final = false;
    *ready = true;
    return CN_OK;
}

/* One step of the merge phase: a group, a list swap at a pass end, or the final merge's setup. */
cn_status sort_merge_step(struct sort_state *sst, bool *ready)
{
    struct sort_work *work = sort_work_of(sst);
    *ready = false;
    if (sst->group_open) {
        bool done = false;
        return sort_group_step(sst, &done);
    }
    uint32_t nxt = 1 - sst->cur;
    const struct sort_list *cur = &work->lists[sst->cur], *next = &work->lists[nxt];
    if (cur->runs == 0) {
        if (next->runs == 0) return sort_ready(sst, ready);
        CN_TRY(sort_list_flush(sst, nxt));
        work->lists[sst->cur].read_pos = 0;
        work->lists[sst->cur].read_count = 0;
        sst->cur = nxt;
        return CN_OK;
    }
    bool final_pass = next->runs == 0 && (sst->spec.one_run ? cur->runs == 1 : cur->runs <= sst->fan);
    if (final_pass) {
        CN_TRY(sort_group_pop(sst, (uint32_t)cur->runs));
        return sort_ready(sst, ready);
    }
    uint32_t count = cur->runs < sst->fan ? (uint32_t)cur->runs : sst->fan;
    if (count == 1) {
        bool got = false;
        uint8_t desc[SORT_DESC_BYTES];
        CN_TRY(sort_list_pop(sst, sst->cur, desc, &got));
        CN_ASSERT(got);
        return sort_list_push(sst, nxt, desc);
    }
    return sort_group_begin(sst, count);
}

/* The next record of the final output: from the merge, or from the sorted area when no run was written. */
cn_status sort_next(struct sorter *sst, cn_slice *key, cn_slice *payload)
{
    struct sort_state *state = (struct sort_state *)sst->state;
    CN_ASSERT(state->phase == SORT_PH_READY || state->phase == SORT_PH_DONE);
    if (state->error != CN_OK) return state->error;
    if (state->phase == SORT_PH_DONE) return CN_EOF;
    state->has_out = false;
    while (!state->has_out) {
        CN_TRY(sort_cancel_check(state));
        if (state->emitted >= state->spec.limit) {
            CN_TRY(sort_flush_pending(state, nullptr));
            break;
        }
        bool pulled = false;
        if (state->mem_final) {
            if (state->mem_pos < state->ent_n) {
                uint32_t off = 0;
                sort_entry(state, state->mem_pos, &off);
                uint32_t key_len = 0, payload_len = 0;
                uint64_t seq = 0;
                const uint8_t *key_x = nullptr, *pos = nullptr;
                sort_view(sort_record_at(state, off), &key_len, &payload_len, &seq, &key_x, &pos);
                CN_TRY(
                    sort_push(state, nullptr, key_x, key_len, seq, (struct sort_src){.mem = pos, .len = payload_len}));
                state->mem_pos++;
                pulled = true;
            }
        } else {
            CN_TRY(sort_pull_one(state, nullptr, &pulled));
        }
        if (!pulled) {
            CN_TRY(sort_flush_pending(state, nullptr));
            break;
        }
    }
    if (!state->has_out) {
        state->phase = SORT_PH_DONE;
        return CN_EOF;
    }
    key->ptr = state->out_slab.ptr;
    key->len = state->out_key_len;
    payload->ptr = (uint8_t *)state->out_slab.ptr + state->out_key_len;
    payload->len = state->out_payload_len;
    return CN_OK;
}
