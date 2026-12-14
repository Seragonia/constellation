/* The KS_JOB row codec. */
#include "alg_internal.h"

#include <string.h>

void alg_job_key(uint8_t out[ALG_JOB_KEY_BYTES], uint64_t job)
{
    out[0] = (uint8_t)(FMT_KS_JOB >> 8);
    out[1] = (uint8_t)FMT_KS_JOB;
    for (uint32_t i = 0; i < 8; i++) out[2 + i] = (uint8_t)(job >> (56 - 8 * i));
}

/* A null, list or map argument: its tag, then its body's length and bytes. Lists the operator builds may pass an
 * inline value's length, so the body is not a value encoding. */
static bool put_value(base_wcursor *cur, const val_ref *value)
{
    if (!base_wr_u8(cur, value->tag)) return false;
    if (value->tag == FMT_TAG_NULL || value->tag == FMT_TAG_LOB_REF) return true;
    return base_wr_leb128(cur, value->u.s.len) && base_wr_bytes(cur, value->u.s.ptr, value->u.s.len);
}

static bool get_value(base_cursor *cur, uint8_t want, val_ref *out)
{
    uint64_t len = 0;
    const uint8_t *bytes = nullptr;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (!base_rd_u8(cur, &out->tag)) return false;
    if (out->tag == FMT_TAG_NULL || out->tag == FMT_TAG_LOB_REF) return true;
    if (out->tag != want || !base_rd_leb128(cur, &len) || !base_rd_bytes(cur, len, &bytes)) return false;
    out->u.s = (cn_slice){bytes, len};
    return true;
}

cn_status alg_job_row_encode(const struct alg_job_row *row, uint8_t *out, uint32_t cap, uint32_t *len)
{
    const struct alg_args *args = &row->args;
    const struct alg_job_status *status = &row->status;
    const uint64_t words[] = {row->csn,
                              row->epoch,
                              args->graph,
                              args->weight_prop,
                              args->seed,
                              row->opts.property,
                              status->acked.major,
                              status->acked.minor,
                              status->units_done,
                              status->units_total,
                              status->rows_hi,
                              status->rows_lo,
                              status->bytes_read,
                              status->bytes_written,
                              status->temp_bytes,
                              status->state_bytes,
                              status->pinned_bytes};
    base_wcursor cur = {out, out + cap};
    bool ok = base_wr_u8(&cur, ALG_JOB_ROW_VERSION) && base_wr_u8(&cur, status->state) &&
              base_wr_u8(&cur, row->opts.mode) && base_wr_u8(&cur, row->opts.resumable ? 1 : 0) &&
              base_wr_u8(&cur, args->dir) && base_wr_u32le(&cur, row->def_version);
    for (uint32_t i = 0; ok && i < sizeof words / sizeof words[0]; i++) ok = base_wr_u64le(&cur, words[i]);
    ok = ok && base_wr_leb128(&cur, row->name.len) && base_wr_bytes(&cur, row->name.ptr, row->name.len);
    ok = ok && put_value(&cur, &args->labels) && put_value(&cur, &args->types) && put_value(&cur, &args->sources) &&
         put_value(&cur, &args->options);
    if (!ok) return CN_ERR_INTERNAL;
    *len = (uint32_t)(cur.p - out);
    return CN_OK;
}

cn_status alg_job_row_decode(cn_slice bytes, struct alg_job_row *out)
{
    *out = (struct alg_job_row){0};
    struct alg_args *args = &out->args;
    struct alg_job_status *status = &out->status;
    uint64_t *const words[] = {&out->csn,
                               &out->epoch,
                               &args->graph,
                               &args->weight_prop,
                               &args->seed,
                               &out->opts.property,
                               &status->acked.major,
                               &status->acked.minor,
                               &status->units_done,
                               &status->units_total,
                               &status->rows_hi,
                               &status->rows_lo,
                               &status->bytes_read,
                               &status->bytes_written,
                               &status->temp_bytes,
                               &status->state_bytes,
                               &status->pinned_bytes};
    base_cursor cur = {bytes.ptr, bytes.ptr + bytes.len};
    uint8_t version = 0, resumable = 0;
    uint64_t name_len = 0;
    bool ok = base_rd_u8(&cur, &version) && version == ALG_JOB_ROW_VERSION && base_rd_u8(&cur, &status->state) &&
              base_rd_u8(&cur, &out->opts.mode) && base_rd_u8(&cur, &resumable) && resumable <= 1 &&
              base_rd_u8(&cur, &args->dir) && base_rd_u32le(&cur, &out->def_version);
    for (uint32_t i = 0; ok && i < sizeof words / sizeof words[0]; i++) ok = base_rd_u64le(&cur, words[i]);
    const uint8_t *name = nullptr;
    ok = ok && base_rd_leb128(&cur, &name_len) && base_rd_bytes(&cur, name_len, &name);
    ok = ok && get_value(&cur, FMT_TAG_LIST, &args->labels) && get_value(&cur, FMT_TAG_LIST, &args->types) &&
         get_value(&cur, FMT_TAG_LIST, &args->sources) && get_value(&cur, FMT_TAG_MAP, &args->options);
    if (!ok || base_cursor_remaining(&cur) != 0) return CN_ERR_CORRUPT_PAGE;
    out->opts.resumable = resumable != 0;
    out->name = (cn_slice){name, name_len};
    return CN_OK;
}
