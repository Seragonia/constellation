/* Park and unpark: a sorter that holds no slab. Its state goes to one park image, a TMP_FORWARD stream whose saved form
 * (TMP_SAVED_BYTES) stays in the handle. Run descriptors and list segments stay on disk, named by the image. */
#include "sort_internal.h"

#include <string.h>

enum : uint32_t {
    SORT_IMG_HEAD = 40,
    SORT_IMG_LIST = 128,
    SORT_IMG_INPUT = 152,
    SORT_IMG_PHASE_DONE = 3,
};

static cn_status sort_img_put(struct sort_state *sst, struct tmp_stream *image, const void *bytes, uint32_t n)
{
    if (n == 0) return CN_OK;
    return sort_fail(sst, tmp_stream_append(image, (cn_slice){bytes, n}));
}

static void sort_put_u32(uint8_t *pos, uint32_t val)
{
    for (uint32_t idx = 0; idx < 4; idx++) pos[idx] = (uint8_t)(val >> (8 * idx));
}

static void sort_put_u64(uint8_t *pos, uint64_t val)
{
    for (uint32_t idx = 0; idx < 8; idx++) pos[idx] = (uint8_t)(val >> (8 * idx));
}

static uint32_t sort_get_u32(const uint8_t *pos)
{
    return (uint32_t)pos[0] | (uint32_t)pos[1] << 8 | (uint32_t)pos[2] << 16 | (uint32_t)pos[3] << 24;
}

static uint64_t sort_get_u64(const uint8_t *pos)
{
    uint64_t val = 0;
    for (uint32_t idx = 0; idx < 8; idx++) val |= (uint64_t)pos[idx] << (8 * idx);
    return val;
}

/* The spill of an area in the open phase, and the merge's group, are finished first; the image holds the rest. */
static cn_status sort_park_prepare(struct sort_state *sst)
{
    struct sort_work *work = sort_work_of(sst);
    if (sst->phase == SORT_PH_OPEN) {
        if (sst->stage != SORT_ST_IDLE || sst->ent_n > 0) {
            bool done = false;
            while (!done) CN_TRY(sort_spill_advance(sst, &done));
        }
        CN_TRY(sort_list_flush(sst, sst->cur));
    }
    if (sst->phase == SORT_PH_MERGE) {
        while (sst->group_open) {
            bool done = false;
            CN_TRY(sort_group_step(sst, &done));
        }
        CN_TRY(sort_list_flush(sst, 0));
        CN_TRY(sort_list_flush(sst, 1));
    }
    if (sst->phase != SORT_PH_READY || (!sst->mem_final && sst->n_inputs <= sst->fan)) return CN_OK;
    /* A memory output parks as one run of its remaining records, so the image names runs only. */
    if (sst->spec.limit != UINT64_MAX) sst->spec.limit -= sst->emitted;
    sst->emitted = 0;
    sst->write_pos = sst->mem_pos;
    CN_TRY(sort_fail(sst, tmp_stream_create(sst->ctx, TMP_FORWARD, &work->out_stream)));
    sst->out_open = true;
    bool done = false;
    if (sst->mem_final) {
        while (!done) CN_TRY(sort_write_step(sst, &work->out_stream, 256, &done));
    } else {
        // A wider merge must resume at the original minimum grant.
        bool more = true;
        while (more && sst->emitted < sst->spec.limit) CN_TRY(sort_pull_one(sst, &work->out_stream, &more));
        for (uint32_t i = 0; i < sst->n_inputs; i++) sort_input_close(sst, i);
    }
    CN_TRY(sort_flush_pending(sst, &work->out_stream));
    CN_TRY(sort_fail(sst, tmp_stream_seal(&work->out_stream)));
    tmp_stream_save(&work->out_stream, work->inputs[0].desc);
    sst->out_open = false;
    memcpy(work->inputs[0].desc + TMP_SAVED_BYTES, &sst->emitted, 8);
    work->inputs[0].offset = 0;
    work->inputs[0].left = sst->emitted;
    work->inputs[0].has_head = false;
    work->inputs[0].parked = true;
    sst->n_inputs = 1;
    sst->mem_final = false;
    /* The run already holds only the records the limit allows, so its final stream takes them all. */
    sst->spec.limit = UINT64_MAX;
    sst->emitted = 0;
    sort_area_release(sst);
    return CN_OK;
}

static cn_status sort_park_write(struct sort_state *sst, struct tmp_stream *image, const uint8_t *keys_saved)
{
    struct sort_work *work = sort_work_of(sst);
    uint8_t head[SORT_IMG_HEAD] = {0};
    head[0] = sst->phase;
    head[1] = (uint8_t)sst->cur;
    head[2] = sst->has_last;
    head[3] = sst->has_pend;
    head[4] = (uint8_t)sst->n_inputs;
    uint64_t limit_left = sst->spec.limit == UINT64_MAX ? UINT64_MAX : sst->spec.limit - sst->emitted;
    if (sst->phase != SORT_PH_READY) limit_left = sst->spec.limit;
    sort_put_u64(head + 8, limit_left);
    // A flushed pending record or a reset last key leaves its lengths behind; the image keeps only live ones.
    sort_put_u32(head + 16, sst->has_last ? sst->last_key_len : 0);
    sort_put_u32(head + 20, sst->has_pend ? sst->pend_key_len : 0);
    sort_put_u64(head + 24, sst->has_pend ? sst->pend_seq : 0);
    sort_put_u32(head + 32, sst->has_pend ? sst->pend_acc_len : 0);
    CN_TRY(sort_img_put(sst, image, head, SORT_IMG_HEAD));
    if (keys_saved != nullptr) CN_TRY(sort_img_put(sst, image, keys_saved, TMP_SAVED_BYTES));
    if (sst->has_last) CN_TRY(sort_img_put(sst, image, work->last_key, sst->last_key_len));
    if (sst->has_pend) {
        CN_TRY(sort_img_put(sst, image, work->pend_key, sst->pend_key_len));
        CN_TRY(sort_img_put(sst, image, work->acc, sst->pend_acc_len));
    }
    for (uint32_t which = 0; which < 2; which++) {
        const struct sort_list *lst = &work->lists[which];
        CN_ASSERT(lst->pend == 0);
        uint32_t rest = lst->read_count - lst->read_pos;
        uint8_t fixed[SORT_IMG_LIST] = {0};
        fixed[0] = lst->has_head;
        memcpy(fixed + 4, lst->head, SORT_DESC_BYTES);
        sort_put_u32(fixed + 116, rest);
        sort_put_u64(fixed + 120, lst->runs);
        CN_TRY(sort_img_put(sst, image, fixed, SORT_IMG_LIST));
        CN_TRY(sort_img_put(sst, image, work->rbuf + SORT_SEG_HEAD + (size_t)lst->read_pos * SORT_DESC_BYTES,
                            rest * SORT_DESC_BYTES));
    }
    for (uint32_t idx = 0; idx < sst->n_inputs; idx++) {
        const struct sort_input *input = &work->inputs[idx];
        uint8_t fixed[SORT_IMG_INPUT] = {0};
        memcpy(fixed, input->desc, SORT_DESC_BYTES);
        sort_put_u64(fixed + 112, input->offset);
        sort_put_u64(fixed + 120, input->left);
        fixed[128] = input->has_head;
        sort_put_u32(fixed + 132, input->key_len);
        sort_put_u32(fixed + 136, input->payload_len);
        sort_put_u64(fixed + 140, input->seq);
        CN_TRY(sort_img_put(sst, image, fixed, SORT_IMG_INPUT));
        if (input->has_head) CN_TRY(sort_img_put(sst, image, input->key, input->key_len));
    }
    return CN_OK;
}

cn_status sort_park(struct sorter *sst)
{
    struct sort_state *state = (struct sort_state *)sst->state;
    if (state->parked) return CN_OK;
    if (state->error != CN_OK) return state->error;
    CN_TRY(sort_cancel_check(state));
    struct sort_work *work = sort_work_of(state);
    CN_TRY(sort_park_prepare(state));
    /* The key stream is sealed by the finish step, so its saved form is complete: the image names it. */
    uint8_t keys_saved[TMP_SAVED_BYTES] = {0};
    if (state->spec.long_keys) {
        CN_ASSERT(state->finishing);
        tmp_stream_save(&work->keys, keys_saved);
    }
    if (state->phase == SORT_PH_READY && !state->mem_final) {
        for (uint32_t idx = 0; idx < state->n_inputs; idx++) {
            struct sort_input *input = &work->inputs[idx];
            if (!input->open) continue;
            input->offset = input->reader.pos;
            tmp_reader_close(&input->reader);
            tmp_stream_save(&input->stream, input->desc);
            input->open = false;
            input->parked = true;
        }
    }
    if (state->phase == SORT_PH_DONE) {
        // The output ended with its inputs open, all read or cut by the limit: no unpark reads them again.
        for (uint32_t idx = 0; idx < state->n_inputs; idx++) sort_input_close(state, idx);
        state->n_inputs = 0;
    }
    CN_TRY(sort_fail(state, tmp_stream_create(state->ctx, TMP_FORWARD, &work->out_stream)));
    state->out_open = true;
    cn_status status = sort_park_write(state, &work->out_stream, state->spec.long_keys ? keys_saved : nullptr);
    if (status == CN_OK) status = sort_fail(state, tmp_stream_seal(&work->out_stream));
    if (status != CN_OK) {
        tmp_stream_drop(&work->out_stream);
        state->out_open = false;
        /* The key stream goes back, so the sorter still reads its keys. */
        if (state->spec.long_keys) sort_fail(state, tmp_stream_load(state->ctx, keys_saved, &work->keys));
        return status;
    }
    tmp_stream_save(&work->out_stream, state->park_saved);
    state->out_open = false;
    if (state->out_slab.ptr != nullptr) {
        mem_slab_put(state->ctx->runtime, state->ctx->account, state->out_slab);
        state->out_slab = (mem_slab){nullptr};
    }
    sort_area_release(state);
    sort_more_release(state);
    mem_slab_put(state->ctx->runtime, state->ctx->account, state->work_slab);
    state->work_slab = (mem_slab){nullptr};
    state->parked = true;
    return CN_OK;
}

/* Reads the image into the workspace: the lists, the pending state, and the inputs' descriptors and heads. The reader
 * is the image's; the caller drops the image after this. */
cn_status sort_park_read(struct sort_state *sst, struct tmp_reader *image)
{
    struct sort_work *work = sort_work_of(sst);
    uint8_t head[SORT_IMG_HEAD];
    CN_TRY(sort_read_exact(sst, image, head, SORT_IMG_HEAD));
    uint8_t keys_saved[TMP_SAVED_BYTES] = {0};
    if (sst->spec.long_keys) CN_TRY(sort_read_exact(sst, image, keys_saved, TMP_SAVED_BYTES));
    uint8_t phase = head[0];
    uint32_t n_inputs = head[4];
    uint32_t last_len = sort_get_u32(head + 16), pend_key_len = sort_get_u32(head + 20),
             acc_len = sort_get_u32(head + 32);
    if (phase > SORT_PH_DONE || head[2] > 1 || head[3] > 1 || n_inputs > SORT_FAN_MAX || last_len > SORT_KEY_MAX ||
        pend_key_len > SORT_KEY_MAX || acc_len > SORT_CHUNK || (phase != SORT_PH_READY && n_inputs != 0) ||
        (head[2] == 0 && last_len != 0) || (head[3] == 0 && (pend_key_len != 0 || acc_len != 0)))
        return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
    sst->phase = phase;
    sst->cur = head[1];
    sst->has_last = head[2] == 1;
    sst->has_pend = head[3] == 1;
    sst->n_inputs = n_inputs;
    sst->spec.limit = sort_get_u64(head + 8);
    sst->last_key_len = last_len;
    sst->pend_key_len = pend_key_len;
    sst->pend_acc_len = acc_len;
    sst->pend_seq = sort_get_u64(head + 24);
    if (sst->has_last) CN_TRY(sort_read_exact(sst, image, work->last_key, last_len));
    if (sst->has_pend) {
        CN_TRY(sort_read_exact(sst, image, work->pend_key, pend_key_len));
        CN_TRY(sort_read_exact(sst, image, work->acc, acc_len));
    }
    for (uint32_t which = 0; which < 2; which++) {
        uint8_t fixed[SORT_IMG_LIST];
        CN_TRY(sort_read_exact(sst, image, fixed, SORT_IMG_LIST));
        struct sort_list *lst = &work->lists[which];
        uint32_t rest = sort_get_u32(fixed + 116);
        if (fixed[0] > 1 || rest > SORT_SEG_RUNS_MAX) return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
        lst->has_head = fixed[0] == 1;
        memcpy(lst->head, fixed + 4, SORT_DESC_BYTES);
        lst->runs = sort_get_u64(fixed + 120);
        lst->pend = 0;
        lst->read_pos = 0;
        lst->read_count = rest;
        CN_TRY(sort_read_exact(sst, image, work->rbuf + SORT_SEG_HEAD, rest * SORT_DESC_BYTES));
    }
    for (uint32_t idx = 0; idx < n_inputs; idx++) {
        struct sort_input *input = &work->inputs[idx];
        uint8_t fixed[SORT_IMG_INPUT];
        CN_TRY(sort_read_exact(sst, image, fixed, SORT_IMG_INPUT));
        memcpy(input->desc, fixed, SORT_DESC_BYTES);
        input->offset = sort_get_u64(fixed + 112);
        input->left = sort_get_u64(fixed + 120);
        input->has_head = fixed[128] == 1;
        input->key_len = sort_get_u32(fixed + 132);
        input->payload_len = sort_get_u32(fixed + 136);
        input->seq = sort_get_u64(fixed + 140);
        if (fixed[128] > 1 || !sort_shape_ok(sst, input->key_len, input->payload_len))
            return sort_fail(sst, CN_ERR_CORRUPT_TEMP);
        if (input->has_head) CN_TRY(sort_read_exact(sst, image, input->key, input->key_len));
        input->parked = true;
        input->open = false;
    }
    /* The key stream loads last, so a failed read of the image leaves no stream loaded. */
    if (sst->spec.long_keys) CN_TRY(sort_fail(sst, tmp_stream_load(sst->ctx, keys_saved, &sort_work_of(sst)->keys)));
    return CN_OK;
}

/* Opens a parked input at its offset: the stream, a reader positioned there, and its head when it has one. */
cn_status sort_input_restore(struct sort_state *sst, uint32_t idx)
{
    struct sort_work *work = sort_work_of(sst);
    struct sort_input *input = &work->inputs[idx];
    if (!input->parked) return CN_OK;
    CN_TRY(sort_fail(sst, tmp_stream_load(sst->ctx, input->desc, &input->stream)));
    cn_status status = tmp_reader_open(&input->stream, &input->reader);
    if (status != CN_OK) {
        tmp_stream_drop(&input->stream);
        return sort_fail(sst, status);
    }
    input->open = true;
    input->parked = false;
    while (input->reader.pos < input->offset) {
        uint64_t left = input->offset - input->reader.pos;
        uint32_t chunk = left < SORT_CHUNK ? (uint32_t)left : SORT_CHUNK;
        CN_TRY(sort_read_exact(sst, &input->reader, work->tail_a, chunk));
    }
    /* A parked input with records left and no head reads its head now. */
    if (input->left > 0 && !input->has_head) {
        CN_TRY(sort_read_head(sst, &input->reader, &input->key_len, &input->payload_len, &input->seq, input->key));
        input->has_head = true;
    }
    return CN_OK;
}

/* Frees the runs of inputs still parked. */
void sort_park_inputs_drop(struct sort_state *sst)
{
    struct sort_work *work = sort_work_of(sst);
    for (uint32_t idx = 0; idx < SORT_FAN_MAX; idx++) {
        if (!work->inputs[idx].parked) continue;
        sort_segment_drop_runs(sst, work->inputs[idx].desc);
        work->inputs[idx].parked = false;
    }
}

cn_status sort_unpark(struct sorter *sst, uint32_t slabs)
{
    struct sort_state *state = (struct sort_state *)sst->state;
    CN_ASSERT(state->parked && slabs >= (state->spec.long_keys ? SORT_SLABS_LONG_MIN : SORT_SLABS_MIN));
    if (state->error != CN_OK) return state->error;
    mem_slab work = {nullptr};
    cn_status status = mem_slab_get(state->ctx->runtime, state->ctx->account, &work);
    if (status != CN_OK) return status == CN_ERR_NO_GRANT ? CN_ERR_INTERNAL : status;
    state->work_slab = work;
    memset(work.ptr, 0, MEM_SLAB_BYTES);
    state->spec.slabs = slabs;
    uint32_t fan_slabs = slabs - (state->spec.long_keys ? 3u : 2u);
    state->fan = fan_slabs < SORT_FAN_MAX ? fan_slabs : SORT_FAN_MAX;
    struct tmp_stream image;
    CN_TRY(sort_fail(state, tmp_stream_load(state->ctx, state->park_saved, &image)));
    struct tmp_reader reader;
    status = tmp_reader_open(&image, &reader);
    if (status != CN_OK) {
        tmp_stream_drop(&image);
        return sort_fail(state, status);
    }
    status = sort_park_read(state, &reader);
    tmp_reader_close(&reader);
    /* The image stays while it is unread: a failed read leaves it named by the state for the close to read again. */
    if (status != CN_OK) return status;
    tmp_stream_drop(&image);
    CN_ASSERT(state->phase != SORT_PH_READY || state->n_inputs <= state->fan);
    state->parked = false;
    state->finishing = state->phase != SORT_PH_OPEN;
    if (state->phase == SORT_PH_READY) {
        CN_TRY(sort_slab_take(state, &state->out_slab));
        state->emitted = 0;
        for (uint32_t idx = 0; idx < state->n_inputs; idx++) CN_TRY(sort_input_restore(state, idx));
    }
    return CN_OK;
}
