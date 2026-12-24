/* Maintenance of the full-text index inside a statement: on_change turns each text change into token records in a temp
 * stream and writes the document rows; flush_step sorts the records and writes postings and frequencies. Builds over
 * existing data make the same records and postings, and bulk-build the trees of the index from them. */
#include "fts_internal.h"

#include "bt.h"
#include "exec.h"
#include "mem.h"
#include "sort.h"
#include "store.h"
#include "txn.h"

enum : uint32_t {
    /* A term's sort form: its dictionary key component, and the FNV-1a of the whole term when that is cut */
    TERM_FORM_MAX = STORE_FT_PART_MAX + 8,
    RECORD_TAIL = 8 + 1 + 8, /* document, kind and position */
    RECORD_KEY_MAX = TERM_FORM_MAX + RECORD_TAIL,
    /* payload kind, the document's token count in LEB128, and the term's bytes or locator */
    RECORD_PAYLOAD_MAX = 1 + 10 + FMT_INLINE_VALUE_MAX,
    SORT_KEEP = 8, /* slabs that the streams, iterators and trees beside a sorter take */
    STEP_ITEMS = 256,
    POSITIONS_BYTES = 32768,
    COPY_BYTES = 4096,
};
enum : uint8_t { KIND_ADD = 0, KIND_DEL = 1, PAYLOAD_NONE = 0, PAYLOAD_BYTES = 1, PAYLOAD_LOB = 2 };
enum : uint8_t { PHASE_IDLE, PHASE_FEED, PHASE_SPILL, PHASE_FINISH, PHASE_WRITE };

/* One record as read back from the sorter, kept across a CN_WAIT. */
struct record {
    uint8_t key[RECORD_KEY_MAX];
    uint32_t key_len;
    uint32_t term_len; /* the term key form's bytes in key */
    uint64_t doc, pos;
    uint64_t doc_tokens; /* the document's token count, of an add */
    uint8_t kind;
    uint8_t payload_kind;
    uint8_t payload[FMT_INLINE_VALUE_MAX];
    uint32_t payload_len;
};

/* The (term, document) whose records are being gathered. */
struct group {
    uint8_t term[TERM_FORM_MAX];
    uint32_t term_len;
    uint8_t kind;
    uint64_t doc, doc_tokens;
};

/* One indexed value of a build's scan, in the scan's order. */
struct doc_row {
    struct store_owner owner;
    uint64_t doc, prop, tokens;
};

/* Lives in one slab of the statement's account, from the first change to stmt_drop. */
struct fts_work {
    struct run_ctx run, flush_run; /* the statement's; the flush stage's grant */
    mem_slab slab;
    struct fts_tok tok;
    struct tmp_stream records, lobs; /* token records; the temp large values their payloads name */
    struct tmp_reader reader;
    struct sorter sorter;
    struct store_iter iter;
    /* the change in progress */
    uint64_t old_doc, old_count, new_count;
    /* the flush */
    uint8_t phase;
    bool streams_open, reader_open, sorter_open, rec_pending, at_end, term_known, group_open, posting_dead, posting_lob,
        spilling;
    struct record rec;
    struct group group;
    struct tmp_reader *counts;            /* a build's doc_rows, which it has no index rows for yet */
    uint64_t counted_doc, counted_tokens; /* the document whose token count was read last */
    uint64_t term_id, positions_n, last_pos;
    lob_loc posting;                 /* a large posting, made once across CN_WAIT */
    struct val_builder spill, build; /* the group's positions past a full buffer; a large posting */
    uint32_t positions_len;
    uint32_t write_step;
    uint8_t positions[POSITIONS_BYTES];
    uint8_t copy[COPY_BYTES];
    uint8_t staging[FMT_INLINE_VALUE_MAX + 64];
};
static_assert(sizeof(struct fts_work) <= MEM_SLAB_BYTES);

struct fts_stmt {
    struct fts_work *work;
};
static_assert(sizeof(struct fts_stmt) <= sizeof(struct store_index_stmt));

static struct fts_work *work_of(struct store_index_stmt *stmt)
{
    return ((struct fts_stmt *)(void *)stmt->state)->work;
}

/* ---- the statement's work ---- */

static cn_status work_new(const struct cat_index *index, const struct run_ctx *ctx, struct fts_work **out)
{
    struct fts_tok_spec spec;
    CN_TRY(fts_spec_decode(index->spec, &spec));
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    struct fts_work *work = slab.ptr;
    memset(work, 0, sizeof *work);
    work->run = *ctx;
    work->slab = slab;
    cn_status status = fts_tok_open(&work->tok, &spec, &work->run);
    if (status != CN_OK) {
        mem_slab_put(ctx->runtime, ctx->account, slab);
        return status;
    }
    *out = work;
    return CN_OK;
}

static cn_status work_open(struct store_index_stmt *stmt, const struct cat_index *index, const struct run_ctx *ctx)
{
    struct fts_stmt *state = (struct fts_stmt *)(void *)stmt->state;
    return state->work != nullptr ? CN_OK : work_new(index, ctx, &state->work);
}

static cn_status streams_open(struct fts_work *work)
{
    if (work->streams_open) return CN_OK;
    CN_TRY(tmp_stream_create(&work->run, TMP_FORWARD, &work->records));
    cn_status status = tmp_stream_create(&work->run, TMP_FORWARD, &work->lobs);
    if (status != CN_OK) {
        tmp_stream_drop(&work->records);
        return status;
    }
    work->streams_open = true;
    return CN_OK;
}

/* Drops every temp large value that the lob list names, then both streams. */
static void streams_drop(struct fts_work *work)
{
    if (!work->streams_open) return;
    if (work->reader_open) tmp_reader_close(&work->reader);
    work->reader_open = false;
    struct tmp_reader reader;
    if (tmp_stream_seal(&work->lobs) == CN_OK && tmp_reader_open(&work->lobs, &reader) == CN_OK) {
        lob_loc loc;
        for (uint32_t got = 0;
             tmp_stream_read(&reader, (uint8_t *)&loc, sizeof loc, &got) == CN_OK && got == sizeof loc;)
            lob_drop_temp(&work->run, &loc);
        tmp_reader_close(&reader);
    }
    tmp_stream_drop(&work->records);
    tmp_stream_drop(&work->lobs);
    work->streams_open = false;
}

/* ---- tokens to records ---- */

struct emit_ctx {
    struct fts_work *work;
    struct txn *txn;
    uint64_t doc;
    uint8_t kind;
};

/* Reads value through the copy buffer into builder, which must be open; every large copy in this file goes through
 * here. */
static cn_status copy_into(struct fts_work *work, struct val_builder *builder, const val_ref *value)
{
    struct val_reader reader;
    cn_status status = val_reader_open(&reader, value, &work->run);
    for (uint32_t got = 0; status == CN_OK;) {
        status = val_reader_read(&reader, work->copy, COPY_BYTES, &got);
        if (status == CN_OK) status = val_builder_append(builder, (cn_slice){work->copy, got});
    }
    return status == CN_EOF ? CN_OK : status;
}

/* Finishes a large value built in builder and lists it to be dropped at the end of the flush. */
static cn_status large_finish(struct fts_work *work, struct val_builder *builder, val_ref *out)
{
    cn_status status = val_builder_finish(builder, out);
    if (status == CN_OK && out->tag != FMT_TAG_LOB_REF) status = CN_ERR_INTERNAL;
    if (status == CN_OK) status = tmp_stream_append(&work->lobs, (cn_slice){out->u.raw, sizeof(lob_loc)});
    if (status != CN_OK && out->tag == FMT_TAG_LOB_REF)
        lob_drop_temp(&work->run, (const lob_loc *)(const void *)out->u.raw);
    val_builder_close(builder);
    return status;
}

/* A copy of a temp large term that the tokenizer is about to drop. */
static cn_status term_copy(struct fts_work *work, const val_ref *token, val_ref *out)
{
    struct val_builder *builder = (struct val_builder *)(void *)work->positions;
    static_assert(sizeof(struct val_builder) <= POSITIONS_BYTES);
    *out = (val_ref){0};
    cn_status status = val_builder_init(builder, &work->run, FMT_TAG_STRING);
    if (status == CN_OK) status = copy_into(work, builder, token);
    if (status != CN_OK) {
        val_builder_close(builder);
        return status;
    }
    return large_finish(work, builder, out);
}

static uint64_t fnv_step(uint64_t hash, cn_slice bytes)
{
    for (size_t i = 0; i < bytes.len; i++) hash = (hash ^ bytes.ptr[i]) * 0x100000001B3ull;
    return hash;
}

/* Term's sort form: the component of its dictionary key, so terms sort as their rows do, then the FNV-1a of the whole
 * term when that is cut, which keeps terms of one hash apart. No form is a prefix of another. */
static cn_status term_form(struct fts_work *work, struct txn *txn, const val_ref *token, base_wcursor *cur, bool *cut)
{
    CN_ASSERT(base_wcursor_remaining(cur) >= TERM_FORM_MAX);
    uint32_t len = 0;
    CN_TRY(store_ft_term_part(txn, token, cur->p, &len, cut));
    cur->p += len;
    if (!*cut) return CN_OK;
    uint64_t fnv = 0xCBF29CE484222325ull;
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, token, &work->run));
    for (cn_status status = CN_OK; status == CN_OK;) {
        uint32_t got = 0;
        status = val_reader_read(&reader, work->copy, COPY_BYTES, &got);
        if (status != CN_OK && status != CN_EOF) return status;
        fnv = fnv_step(fnv, (cn_slice){work->copy, got});
    }
    CN_ASSERT(base_wr_u64be(cur, fnv));
    return CN_OK;
}

/* A record: key length u16, key, payload kind u8, payload length u16, payload. */
static cn_status emit_record(void *arg, const val_ref *token, uint64_t pos)
{
    struct emit_ctx *emit = arg;
    struct fts_work *work = emit->work;
    uint8_t *buf = work->staging;
    base_wcursor cur = {buf + 2, buf + sizeof work->staging};
    bool cut = false;
    CN_TRY(term_form(work, emit->txn, token, &cur, &cut));
    CN_ASSERT(base_wr_u64be(&cur, emit->doc) && base_wr_u8(&cur, emit->kind) && base_wr_u64be(&cur, pos));
    uint32_t key_len = (uint32_t)(cur.p - buf - 2);
    buf[0] = (uint8_t)(key_len >> 8);
    buf[1] = (uint8_t)key_len;
    // The whole text of a cut term rides along: its dictionary row holds it.
    uint8_t kind = !cut ? PAYLOAD_NONE : token->tag == FMT_TAG_STRING ? PAYLOAD_BYTES : PAYLOAD_LOB;
    CN_TRY(tmp_stream_append(&work->records, (cn_slice){buf, (size_t)(cur.p - buf)}));
    uint8_t head[3] = {kind, 0, 0};
    if (kind == PAYLOAD_NONE) return tmp_stream_append(&work->records, (cn_slice){head, sizeof head});
    val_ref copy;
    cn_slice payload = token->u.s;
    if (kind == PAYLOAD_LOB) {
        CN_TRY(term_copy(work, token, &copy));
        payload = (cn_slice){copy.u.raw, sizeof(lob_loc)};
    }
    head[1] = (uint8_t)(payload.len >> 8);
    head[2] = (uint8_t)payload.len;
    CN_TRY(tmp_stream_append(&work->records, (cn_slice){head, sizeof head}));
    return tmp_stream_append(&work->records, payload);
}

static bool is_text(const val_ref *value)
{
    if (value == nullptr) return false;
    if (value->tag == FMT_TAG_STRING) return true;
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    return value->tag == FMT_TAG_LOB_REF && loc->lob.inner_tag == FMT_TAG_STRING;
}

/* ---- the callbacks ---- */

/* The sorter and the builders fail for good when a page is refused, a record read in part is lost, and one
 * written would be there twice: the statement ends, where the refusal of a store call only delays it. */
static cn_status no_retry(cn_status status)
{
    return status == CN_ERR_NO_FRAME ? CN_ERR_MEMORY_LIMIT : status;
}

/* An index of another version takes no write: on_change, which has the statement's error, refuses it by name. */
static cn_status fts_prepare(struct txn *txn, const struct cat_index *index, const val_ref *new_v,
                             struct store_index_stmt *, struct sch_wait_desc *wait, struct store_index_prep *out)
{
    struct fts_tok_spec spec;
    const cn_status status = fts_spec_decode(index->spec, &spec);
    if (status == CN_ERR_INDEX_VERSION) return CN_OK;
    CN_TRY(status);
    if (!is_text(new_v)) return CN_OK;
    return txn_seq_take(txn, FMT_SEQ_DOCUMENT, index->graph, 1, wait, &out->ids[0]);
}

/* The old document of (owner, prop) and its token count, read before anything of this change is installed. */
static cn_status old_document(struct fts_work *work, struct txn *txn, const struct cat_index *index,
                              const struct store_owner *owner, uint64_t prop)
{
    uint8_t key[FTS_KEY_MAX], value[FMT_INLINE_VALUE_MAX];
    uint32_t len = 0;
    bool found = false;
    work->old_doc = work->old_count = 0;
    CN_TRY(fts_point_read(&work->iter, txn, &work->run, FMT_KS_FT_OWNER, index, fts_key_owner(key, index, owner, prop),
                          value, sizeof value, &len, &found));
    if (!found) return CN_OK;
    base_cursor cur = {value, value + len};
    if (!base_rd_u64le(&cur, &work->old_doc) || work->old_doc == 0 || base_cursor_remaining(&cur) != 0)
        return CN_ERR_CORRUPT_PAGE;
    CN_TRY(fts_point_read(&work->iter, txn, &work->run, FMT_KS_FT_DOC, index, fts_key_doc(key, index, work->old_doc),
                          value, sizeof value, &len, &found));
    if (!found) return CN_ERR_CORRUPT_PAGE;
    struct store_owner element;
    uint64_t owner_id = 0;
    return fts_doc_decode(value, len, &element, &owner_id, &work->old_count);
}

/* The KS_FT_DOC value: the owner value, prop and the token count, as a bytes value in staging. */
static val_ref doc_value(struct fts_work *work, const struct store_owner *owner, uint64_t prop, uint64_t count)
{
    uint8_t *buf = work->staging;
    base_wcursor cur = {buf, buf + sizeof work->staging};
    CN_ASSERT(base_wr_u8(&cur, owner->kind) && base_wr_u64le(&cur, owner->graph));
    if (owner->kind == FMT_TAG_NODE) {
        CN_ASSERT(base_wr_u64le(&cur, owner->node));
    } else {
        CN_ASSERT(base_wr_u64le(&cur, owner->node) && base_wr_u64le(&cur, owner->type) &&
                  base_wr_u64le(&cur, owner->dst) && base_wr_u64le(&cur, owner->rel_id));
    }
    const struct fmt_ft_doc_tail tail = {.prop = prop, .token_count = count};
    CN_ASSERT(fmt_ft_doc_tail_encode(&tail, &cur));
    return (val_ref){.tag = FMT_TAG_BYTES, .u.s = {buf, (size_t)(cur.p - buf)}};
}

struct name_sink {
    struct val_sink sink;
    uint8_t bytes[BASE_DIAG_NAME_BYTES];
    uint32_t n;
};

static cn_status name_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct name_sink *name = (struct name_sink *)(void *)sink;
    const uint32_t take = n < sizeof name->bytes - name->n ? n : (uint32_t)sizeof name->bytes - name->n;
    memcpy(name->bytes + name->n, bytes, take);
    name->n += take;
    return CN_OK;
}

/* Sets CN_ERR_INDEX_VERSION in the statement's error, naming the index by the first bytes of its name. */
static cn_status version_refuse(struct txn *txn, const struct cat_index *index, const struct run_ctx *ctx)
{
    struct name_sink name = {.sink = {name_write}};
    const cn_status named = store_name_get(txn, FMT_NAME_SCHEMA, index->id, &name.sink);
    if (named != CN_OK && named != CN_ERR_ENTITY_NOT_FOUND) return named;
    base_error_set(ctx->error, CN_ERR_INDEX_VERSION, 0, "the full-text index has another tokenizer or format version");
    base_error_set_diag(ctx->error, CN_DIAG_OTHER, (cn_slice){name.bytes, name.n});
    return CN_ERR_INDEX_VERSION;
}

/* Step 0 tokenizes; steps 1 to 5 are the installs, each made only once across CN_WAIT. */
static cn_status fts_on_change(struct txn *txn, const struct cat_index *index, const struct store_owner *owner,
                               uint64_t prop, const val_ref *old_v, const val_ref *new_v, struct store_index_stmt *stmt,
                               const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                               struct store_index_prep *prep)
{
    const cn_status opened = work_open(stmt, index, ctx);
    if (opened == CN_ERR_INDEX_VERSION) return version_refuse(txn, index, ctx);
    CN_TRY(opened);
    struct fts_work *work = work_of(stmt);
    const uint64_t new_doc = prep->ids[0];
    if (prep->done == 0) {
        CN_TRY(streams_open(work));
        CN_TRY(old_document(work, txn, index, owner, prop));
        work->new_count = 0;
        uint64_t count = 0;
        if (work->old_doc != 0 && is_text(old_v)) {
            struct emit_ctx emit = {work, txn, work->old_doc, KIND_DEL};
            CN_TRY(no_retry(fts_tokenize_value(&work->tok, old_v, emit_record, &emit, &count)));
        }
        if (new_doc != 0) {
            struct emit_ctx emit = {work, txn, new_doc, KIND_ADD};
            CN_TRY(no_retry(fts_tokenize_value(&work->tok, new_v, emit_record, &emit, &work->new_count)));
        }
        prep->done = 1;
    }
    uint8_t key[FTS_KEY_MAX];
    const bool had = work->old_doc != 0, has = new_doc != 0;
    for (; prep->done <= 5; prep->done++) {
        switch (prep->done) {
        case 1:
            if (had) CN_TRY(store_del(txn, wst, wait, fts_key_doc(key, index, work->old_doc)));
            break;
        case 2:
            if (has) {
                val_ref value = doc_value(work, owner, prop, work->new_count);
                CN_TRY(store_put(txn, wst, wait, fts_key_doc(key, index, new_doc), &value));
            }
            break;
        case 3:
            if (has) {
                uint8_t doc[8];
                base_wcursor cur = {doc, doc + sizeof doc};
                CN_ASSERT(base_wr_u64le(&cur, new_doc));
                CN_TRY(
                    store_put_raw(txn, wst, wait, fts_key_owner(key, index, owner, prop), (cn_slice){doc, sizeof doc}));
            } else if (had) {
                CN_TRY(store_del(txn, wst, wait, fts_key_owner(key, index, owner, prop)));
            }
            break;
        case 4:
            if (had != has)
                CN_TRY(store_add(txn, wst, wait, fts_key_stat(key, index, FMT_FT_STAT_DOCS, 0), has ? 1 : -1));
            break;
        default:
            if (work->new_count != work->old_count)
                CN_TRY(store_add(txn, wst, wait, fts_key_stat(key, index, FMT_FT_STAT_TOKENS, 0),
                                 (int64_t)(work->new_count - work->old_count)));
            break;
        }
        memset(wst, 0, sizeof *wst);
    }
    return CN_OK;
}

/* ---- the flush ---- */

static cn_status read_exact(struct tmp_reader *reader, uint8_t *dst, uint32_t len, bool *eof)
{
    for (uint32_t done = 0; done < len;) {
        uint32_t got = 0;
        cn_status status = tmp_stream_read(reader, dst + done, len - done, &got);
        if (status == CN_EOF && done == 0) {
            *eof = true;
            return CN_OK;
        }
        if (status == CN_EOF) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        done += got;
    }
    *eof = false;
    return CN_OK;
}

/* The parts of the record's key: the term form, the document, the kind, and the position. */
static cn_status record_split(struct record *rec)
{
    if (rec->key_len < RECORD_TAIL) return CN_ERR_CORRUPT_TEMP;
    rec->term_len = rec->key_len - RECORD_TAIL;
    base_cursor cur = {rec->key + rec->term_len, rec->key + rec->key_len};
    CN_ASSERT(base_rd_u64be(&cur, &rec->doc) && base_rd_u8(&cur, &rec->kind) && base_rd_u64be(&cur, &rec->pos));
    return CN_OK;
}

/* The token count of a document whose records are being read; they stand together. A document replaced later in the
 * statement has no row and needs none. */
static cn_status doc_count(struct fts_work *work, struct txn *txn, const struct cat_index *index, uint64_t doc,
                           uint64_t *out)
{
    if (work->counted_doc != doc) {
        work->counted_tokens = 0;
        if (work->counts != nullptr) {
            struct doc_row row = {0};
            while (row.doc != doc) {
                bool eof = false;
                CN_TRY(read_exact(work->counts, (uint8_t *)&row, sizeof row, &eof));
                if (eof) return CN_ERR_CORRUPT_TEMP;
            }
            work->counted_tokens = row.tokens;
        } else {
            uint8_t key[FTS_KEY_MAX], value[FMT_INLINE_VALUE_MAX];
            uint32_t len = 0;
            bool found = false;
            CN_TRY(fts_point_read(&work->iter, txn, &work->flush_run, FMT_KS_FT_DOC, index,
                                  fts_key_doc(key, index, doc), value, sizeof value, &len, &found));
            struct store_owner element;
            uint64_t owner_id = 0;
            if (found) CN_TRY(fts_doc_decode(value, len, &element, &owner_id, &work->counted_tokens));
        }
        work->counted_doc = doc;
    }
    *out = work->counted_tokens;
    return CN_OK;
}

/* Reads the next record of the stream into rec, as its sorter key and payload. */
static cn_status stream_next(struct fts_work *work, bool *eof)
{
    uint8_t head[2];
    CN_TRY(read_exact(&work->reader, head, 2, eof));
    if (*eof) return CN_OK;
    struct record *rec = &work->rec;
    rec->key_len = (uint32_t)head[0] << 8 | head[1];
    if (rec->key_len > RECORD_KEY_MAX) return CN_ERR_CORRUPT_TEMP;
    bool end = false;
    uint8_t phead[3] = {0};
    CN_TRY(read_exact(&work->reader, rec->key, rec->key_len, &end));
    if (!end) CN_TRY(read_exact(&work->reader, phead, 3, &end));
    rec->payload_kind = phead[0];
    rec->payload_len = (uint32_t)phead[1] << 8 | phead[2];
    if (end || rec->payload_len > sizeof rec->payload) return CN_ERR_CORRUPT_TEMP;
    if (rec->payload_len != 0) CN_TRY(read_exact(&work->reader, rec->payload, rec->payload_len, &end));
    return end ? CN_ERR_CORRUPT_TEMP : record_split(rec);
}

static cn_status sorter_open(struct fts_work *work, const struct run_ctx *ctx)
{
    work->flush_run = *ctx;
    work->rec_pending = work->at_end = work->term_known = work->group_open = false;
    work->write_step = 0;
    CN_TRY(tmp_stream_seal(&work->records));
    CN_TRY(tmp_reader_open(&work->records, &work->reader));
    work->reader_open = true;
    const struct sort_spec spec = {.slabs = SORT_SLABS_MIN,
                                   .prefix_len = RECORD_KEY_MAX,
                                   .share = sort_share(&work->flush_run, SORT_SLABS_MIN, SORT_KEEP),
                                   .limit = UINT64_MAX};
    CN_TRY(sort_open(&work->sorter, &work->flush_run, &spec));
    work->sorter_open = true;
    return CN_OK;
}

/* One sorted record. */
static cn_status sorted_next(struct fts_work *work, bool *eof)
{
    cn_slice key, payload;
    cn_status status = sort_next(&work->sorter, &key, &payload);
    *eof = status == CN_EOF;
    if (*eof) return CN_OK;
    CN_TRY(status);
    struct record *rec = &work->rec;
    base_cursor cur = {payload.ptr, payload.ptr + payload.len};
    if (key.len > RECORD_KEY_MAX || !base_rd_u8(&cur, &rec->payload_kind) || !base_rd_leb128(&cur, &rec->doc_tokens) ||
        base_cursor_remaining(&cur) > sizeof rec->payload)
        return CN_ERR_CORRUPT_TEMP;
    memcpy(rec->key, key.ptr, key.len);
    rec->key_len = (uint32_t)key.len;
    rec->payload_len = (uint32_t)base_cursor_remaining(&cur);
    memcpy(rec->payload, cur.p, rec->payload_len);
    return record_split(rec);
}

static bool same_term(const struct fts_work *work)
{
    return work->term_known && work->rec.term_len == work->group.term_len &&
           memcmp(work->rec.key, work->group.term, work->group.term_len) == 0;
}

/* The record's term becomes the known one, before any of its documents is open. */
static void term_begin(struct fts_work *work)
{
    memcpy(work->group.term, work->rec.key, work->rec.term_len);
    work->group.term_len = work->rec.term_len;
    work->term_known = true;
}

static void group_begin(struct fts_work *work)
{
    work->group.kind = work->rec.kind;
    work->group.doc = work->rec.doc;
    work->group.doc_tokens = work->rec.doc_tokens;
    work->group_open = true;
    work->posting_dead = work->posting_lob = false;
    work->positions_n = work->positions_len = 0;
}

/* The record's term: the component's bytes between its rank and its 0x00 0x00 (no token has a 0x00); or the whole term
 * as payload carries. */
static val_ref record_term(const struct record *rec)
{
    if (rec->payload_kind == PAYLOAD_NONE)
        return (val_ref){.tag = FMT_TAG_STRING, .u.s = {rec->key + 1, rec->term_len - 3}};
    if (rec->payload_kind == PAYLOAD_BYTES)
        return (val_ref){.tag = FMT_TAG_STRING, .u.s = {rec->payload, rec->payload_len}};
    val_ref out = {.tag = FMT_TAG_LOB_REF};
    memcpy(out.u.raw, rec->payload, sizeof(lob_loc));
    return out;
}

static void spill_abort(struct fts_work *work)
{
    if (work->spilling) val_builder_close(&work->spill);
    work->spilling = false;
}

/* Whether a value of tag with len content bytes is stored inline. */
static bool fits_inline(uint8_t tag, size_t len)
{
    uint8_t head[16];
    base_wcursor cur = {head, head + sizeof head};
    CN_ASSERT(fmt_value_head_encode(&(struct fmt_value_head){.count = len, .byte_len = len, .tag = tag}, &cur));
    return (size_t)(cur.p - head) + len <= FMT_INLINE_VALUE_MAX;
}

/* Builds the large posting: head, the spilled positions, then the buffered ones. */
static cn_status posting_large(struct fts_work *work, cn_slice head, val_ref *out)
{
    val_ref spilled = {0};
    cn_status status = CN_OK;
    if (work->spilling) {
        status = val_builder_finish(&work->spill, &spilled);
        if (status != CN_OK) {
            spill_abort(work);
            return status;
        }
    }
    status = val_builder_init(&work->build, &work->run, FMT_TAG_BYTES);
    if (status == CN_OK) status = val_builder_append(&work->build, head);
    if (status == CN_OK && work->spilling) status = copy_into(work, &work->build, &spilled);
    if (status == CN_OK) status = val_builder_append(&work->build, (cn_slice){work->positions, work->positions_len});
    if (spilled.tag == FMT_TAG_LOB_REF) lob_drop_temp(&work->run, (const lob_loc *)(const void *)spilled.u.raw);
    spill_abort(work);
    if (status != CN_OK) {
        val_builder_close(&work->build);
        return status;
    }
    return large_finish(work, &work->build, out);
}

/* Posting of the closed add-only group: tf, the document's token count, and delta-coded positions. */
static cn_status posting_value(struct fts_work *work, val_ref *out)
{
    uint8_t *buf = work->staging;
    base_wcursor cur = {buf, buf + sizeof work->staging};
    const struct fmt_posting_head head = {.tf = work->positions_n, .doc_tokens = work->group.doc_tokens};
    CN_ASSERT(fmt_posting_head_encode(&head, &cur));
    if (work->posting_lob) {
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->u.raw, &work->posting, sizeof work->posting);
        return CN_OK;
    }
    const size_t head_len = (size_t)(cur.p - buf);
    if (work->spilling || !fits_inline(FMT_TAG_BYTES, head_len + work->positions_len)) {
        // Large postings need store to accept large values; the bytes are already complete for when it does.
        CN_TRY(posting_large(work, (cn_slice){buf, head_len}, out));
        memcpy(&work->posting, out->u.raw, sizeof work->posting);
        work->posting_lob = true;
        return CN_OK;
    }
    CN_ASSERT(base_wr_bytes(&cur, work->positions, work->positions_len));
    *out = (val_ref){.tag = FMT_TAG_BYTES, .u.s = {buf, (size_t)(cur.p - buf)}};
    return CN_OK;
}

/* The writes of the closed (term, document) group, each made once across CN_WAIT: the posting or its tombstone, then
 * the document frequency. */
static cn_status group_close(struct fts_work *work, struct txn *txn, const struct cat_index *index,
                             struct store_wstate *wst, struct sch_wait_desc *wait)
{
    const bool adds = work->group.kind == KIND_ADD, dels = work->posting_dead || work->group.kind == KIND_DEL;
    if (adds && dels) { // made and replaced inside the window
        spill_abort(work);
        return CN_OK;
    }
    uint8_t key[FTS_KEY_MAX];
    if (work->write_step == 0) {
        if (adds) {
            val_ref value;
            CN_TRY(no_retry(posting_value(work, &value)));
            CN_TRY(store_put(txn, wst, wait, fts_key_post(key, index, work->term_id, work->group.doc), &value));
        } else {
            CN_TRY(store_del(txn, wst, wait, fts_key_post(key, index, work->term_id, work->group.doc)));
        }
        memset(wst, 0, sizeof *wst);
        work->write_step = 1;
    }
    CN_TRY(store_add(txn, wst, wait, fts_key_stat(key, index, FMT_FT_STAT_DF, work->term_id), adds ? 1 : -1));
    memset(wst, 0, sizeof *wst);
    work->write_step = 0;
    return CN_OK;
}

static cn_status position_add(struct fts_work *work, uint64_t pos)
{
    uint8_t leb[10];
    base_wcursor cur = {leb, leb + sizeof leb};
    CN_ASSERT(base_wr_leb128(&cur, work->positions_n == 0 ? pos : pos - work->last_pos));
    uint32_t len = (uint32_t)(cur.p - leb);
    if (len > POSITIONS_BYTES - work->positions_len) {
        if (!work->spilling) {
            work->spilling = true;
            CN_TRY(val_builder_init(&work->spill, &work->run, FMT_TAG_BYTES));
        }
        CN_TRY(val_builder_append(&work->spill, (cn_slice){work->positions, work->positions_len}));
        work->positions_len = 0;
    }
    memcpy(work->positions + work->positions_len, leb, len);
    work->positions_len += len;
    work->positions_n++;
    work->last_pos = pos;
    return CN_OK;
}

/* Takes rec into the open group, or closes that group and opens a new one at rec. */
static cn_status write_record(struct fts_work *work, struct txn *txn, const struct cat_index *index,
                              struct store_wstate *wst, struct sch_wait_desc *wait)
{
    const struct record *rec = &work->rec;
    if (work->group_open && (rec->doc != work->group.doc || !same_term(work))) {
        CN_TRY(group_close(work, txn, index, wst, wait));
        work->group_open = false;
    }
    if (!work->group_open) {
        if (!same_term(work)) {
            // A new term: its id is looked up once per term, and interned when new.
            val_ref term = record_term(rec);
            CN_TRY(store_intern_n(txn, wst, wait, FMT_KS_FT_TERM, 0, index->graph, index->key_index, &term, 1,
                                  &work->term_id));
            memset(wst, 0, sizeof *wst);
            term_begin(work);
        }
        group_begin(work);
    }
    if (rec->kind == KIND_DEL)
        work->posting_dead = true;
    else
        CN_TRY(no_retry(position_add(work, rec->pos)));
    return CN_OK;
}

/* The record read last into the sorter, or PHASE_SPILL while the full run area must be written first. */
static cn_status record_sort(struct fts_work *work)
{
    const struct record *rec = &work->rec;
    uint8_t payload[RECORD_PAYLOAD_MAX];
    base_wcursor cur = {payload, payload + sizeof payload};
    CN_ASSERT(base_wr_u8(&cur, rec->payload_kind) && base_wr_leb128(&cur, rec->doc_tokens) &&
              base_wr_bytes(&cur, rec->payload, rec->payload_len));
    bool stored = false;
    CN_TRY(sort_add(&work->sorter, rec->key, rec->key_len, 0, payload, (uint32_t)(cur.p - payload), &stored));
    if (!stored) work->phase = PHASE_SPILL;
    return CN_OK;
}

/* One turn of sorting the token records with ctx's grant; the phase becomes PHASE_WRITE when sorted_next may be
 * called. */
static cn_status records_sort_step(struct fts_work *work, struct txn *txn, const struct cat_index *index,
                                   const struct run_ctx *ctx)
{
    switch (work->phase) {
    case PHASE_IDLE:
        CN_TRY(sorter_open(work, ctx));
        work->phase = PHASE_FEED;
        return CN_OK;
    case PHASE_SPILL: {
        bool spilled = false;
        CN_TRY(sort_spill_step(&work->sorter, &spilled));
        if (!spilled) return CN_OK;
        work->phase = PHASE_FEED;
        return record_sort(work);
    }
    case PHASE_FEED:
        for (uint32_t item = 0; item < STEP_ITEMS && work->phase == PHASE_FEED; item++) {
            if (!work->rec_pending) {
                bool eof = false;
                CN_TRY(stream_next(work, &eof));
                if (eof) {
                    tmp_reader_close(&work->reader);
                    work->reader_open = false;
                    work->phase = PHASE_FINISH;
                    return CN_OK;
                }
                work->rec.doc_tokens = 0;
                work->rec_pending = true;
            }
            if (work->rec.kind == KIND_ADD) CN_TRY(doc_count(work, txn, index, work->rec.doc, &work->rec.doc_tokens));
            work->rec_pending = false;
            CN_TRY(record_sort(work));
        }
        return CN_OK;
    case PHASE_FINISH: {
        bool ready = false;
        CN_TRY(sort_finish_step(&work->sorter, &ready));
        if (ready) work->phase = PHASE_WRITE;
        return CN_OK;
    }
    default: return CN_OK;
    }
}

static cn_status fts_flush_step(struct txn *txn, const struct cat_index *index, struct store_index_stmt *stmt,
                                const struct run_ctx *ctx, struct store_wstate *wst, struct sch_wait_desc *wait,
                                bool *done)
{
    struct fts_work *work = work_of(stmt);
    *done = false;
    if (work == nullptr || !work->streams_open) {
        *done = true;
        return CN_OK;
    }
    if (work->phase != PHASE_WRITE) {
        const cn_status status = records_sort_step(work, txn, index, ctx);
        return work->rec_pending ? status : no_retry(status);
    }
    // PHASE_WRITE: a record read before a CN_WAIT is written again before the next one is read.
    if (!work->rec_pending && !work->at_end) {
        CN_TRY(no_retry(sorted_next(work, &work->at_end)));
        work->rec_pending = !work->at_end;
    }
    if (work->rec_pending) {
        CN_TRY(write_record(work, txn, index, wst, wait));
        work->rec_pending = false;
        return CN_OK;
    }
    if (work->group_open) CN_TRY(group_close(work, txn, index, wst, wait));
    work->group_open = false;
    sort_close(&work->sorter);
    work->sorter_open = false;
    streams_drop(work);
    work->phase = PHASE_IDLE;
    *done = true;
    return CN_OK;
}

static void work_free(struct fts_work *work)
{
    if (work->sorter_open) sort_close(&work->sorter);
    spill_abort(work);
    streams_drop(work);
    fts_tok_close(&work->tok);
    mem_slab_put(work->run.runtime, work->run.account, work->slab);
}

static void fts_stmt_drop(struct store_index_stmt *stmt)
{
    struct fts_work *work = work_of(stmt);
    if (work == nullptr) return;
    work_free(work);
    memset(stmt, 0, sizeof *stmt);
}

/* ---- builds over existing data ---- */

enum : uint8_t {
    BUILD_SCAN,
    BUILD_DOCS,
    BUILD_OWNER_FEED,
    BUILD_OWNER_TREE,
    BUILD_TOKENS,
    BUILD_POSTINGS,
    BUILD_STATS,
    BUILD_PUBLISH,
    BUILD_DONE,
};
enum : uint32_t { TREE_DOC, TREE_OWNER, TREE_TERM, TREE_POST, TREE_STAT, TREES };
enum : uint32_t { STREAM_DOCS, STREAM_DF, STREAMS }; /* doc_rows; each term's id and document frequency */
enum : uint32_t {
    DOC_BATCH = 256,
    TERM_BATCH = 1024,
    BUILD_KEY_MAX = FTS_KEY_MAX + STORE_FT_PART_MAX + FMT_KEY_DISAMB_BYTES,
    STAT_VALUE_BYTES = 17,
};

/* Lives in a slab of the build's account; the token work takes a second one. */
struct build_work {
    struct fts_owners owners;
    struct fts_work *work;
    mem_slab slab;
    struct txn *txn;
    const struct cat_index *index;
    struct store_owner owner;
    struct tmp_stream streams[STREAMS];
    struct tmp_reader readers[STREAMS];
    struct store_tree_build trees[TREES];
    struct store_tree_ref refs[TREES];
    uint64_t rows[TREES];
    uint64_t doc_next, doc_left; /* document ids taken and not given yet */
    uint64_t id_next, id_left;   /* term ids, as well */
    uint64_t n_docs, n_tokens;
    uint64_t df[2];  /* the open term's id and its document frequency so far, or the pair read back */
    uint32_t disamb; /* the last cut term's */
    uint32_t key_len, payload_len, row_tree;
    uint8_t phase, stat_head;
    bool owners_open, owner_pending, spilling, at_end;
    bool pending, row_lob; /* key and payload hold a row not yet taken: of row_tree, its value a temp large one */
    bool rec_read;         /* the sorted record read last is not used up */
    bool stream_open[STREAMS], reader_open[STREAMS], tree_open[TREES];
    uint8_t key[BUILD_KEY_MAX];
    uint8_t payload[FMT_INLINE_VALUE_MAX];
};
static_assert(sizeof(struct build_work) <= MEM_SLAB_BYTES);

/* A value encoding into a fixed buffer. */
struct val_sink_buf {
    struct val_sink sink;
    uint8_t *ptr;
    uint32_t len, cap;
};

static cn_status sink_buf_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct val_sink_buf *buf = (struct val_sink_buf *)sink;
    if (n > buf->cap - buf->len) return CN_ERR_INTERNAL;
    memcpy(buf->ptr + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

struct build_state {
    struct build_work *bld;
};
static_assert(sizeof(struct build_state) <= sizeof(struct fts_build));

static struct build_work *build_of(struct fts_build *build)
{
    return ((struct build_state *)(void *)build->state)->bld;
}

static cn_status stream_new(struct build_work *bld, uint32_t which, enum tmp_mode mode)
{
    CN_TRY(tmp_stream_create(&bld->work->run, mode, &bld->streams[which]));
    bld->stream_open[which] = true;
    return CN_OK;
}

static cn_status reader_new(struct build_work *bld, uint32_t which)
{
    if (!bld->reader_open[which]) CN_TRY(tmp_reader_open(&bld->streams[which], &bld->readers[which]));
    bld->reader_open[which] = true;
    return CN_OK;
}

static void stream_end(struct build_work *bld, uint32_t which)
{
    if (bld->reader_open[which]) tmp_reader_close(&bld->readers[which]);
    if (bld->stream_open[which]) tmp_stream_drop(&bld->streams[which]);
    bld->reader_open[which] = bld->stream_open[which] = false;
}

static cn_status tree_open(struct build_work *bld, uint32_t tree, uint16_t keyspace)
{
    if (bld->tree_open[tree]) return CN_OK;
    CN_TRY(store_tree_build_open(bld->txn, keyspace, bld->index->graph, bld->index->key_index, &bld->trees[tree]));
    bld->tree_open[tree] = true;
    return CN_OK;
}

static cn_status tree_add(struct build_work *bld, uint32_t tree, struct sch_wait_desc *wait, cn_slice key,
                          cn_slice value, bool lob)
{
    CN_TRY(store_tree_build_add(&bld->trees[tree], wait, key, value, lob));
    bld->rows[tree]++;
    return CN_OK;
}

/* A tree without rows is given back: there is nothing to publish, and the first write makes the entries of the
 * keyspace. */
static cn_status tree_end(struct build_work *bld, uint32_t tree, struct sch_wait_desc *wait)
{
    if (bld->rows[tree] == 0)
        CN_TRY(store_tree_build_abort(&bld->trees[tree], wait));
    else
        CN_TRY(store_tree_build_end(&bld->trees[tree], wait, &bld->refs[tree]));
    bld->tree_open[tree] = false;
    return CN_OK;
}

static cn_status publish(struct build_work *bld)
{
    struct store_tree_ref refs[TREES];
    uint64_t n = 0;
    for (uint32_t i = 0; i < TREES; i++)
        if (bld->rows[i] != 0) refs[n++] = bld->refs[i];
    return n == 0 ? CN_OK : store_tree_publish(bld->txn, refs, n);
}

/* Puts the pending record into the sorter; false while a full run area is spilling, one turn per call. */
static cn_status feed_pending(struct build_work *bld, bool *added)
{
    struct fts_work *work = bld->work;
    *added = false;
    if (bld->spilling) {
        bool spilled = false;
        CN_TRY(sort_spill_step(&work->sorter, &spilled));
        if (!spilled) return CN_OK;
        bld->spilling = false;
    }
    bool stored = false;
    CN_TRY(sort_add(&work->sorter, bld->key, bld->key_len, 0, bld->payload, bld->payload_len, &stored));
    bld->spilling = !stored;
    *added = stored;
    return CN_OK;
}

static cn_status build_sorter_open(struct build_work *bld, uint32_t prefix_len)
{
    struct fts_work *work = bld->work;
    const struct sort_spec spec = {.slabs = SORT_SLABS_MIN,
                                   .prefix_len = prefix_len,
                                   .share = sort_share(&work->run, SORT_SLABS_MIN, SORT_KEEP),
                                   .limit = UINT64_MAX};
    CN_TRY(sort_open(&work->sorter, &work->run, &spec));
    work->sorter_open = true;
    bld->pending = bld->spilling = bld->at_end = false;
    return CN_OK;
}

/* Reads one sorted record into key and payload; *eof is set at the end, where the drained sorter is closed. */
static cn_status sorted_take(struct build_work *bld, bool *eof)
{
    cn_slice key, payload;
    const cn_status status = sort_next(&bld->work->sorter, &key, &payload);
    *eof = status == CN_EOF;
    if (*eof) {
        sort_close(&bld->work->sorter);
        bld->work->sorter_open = false;
        return CN_OK;
    }
    CN_TRY(status);
    if (key.len > sizeof bld->key || payload.len > sizeof bld->payload) return CN_ERR_CORRUPT_TEMP;
    memcpy(bld->key, key.ptr, key.len);
    memcpy(bld->payload, payload.ptr, payload.len);
    bld->key_len = (uint32_t)key.len;
    bld->payload_len = (uint32_t)payload.len;
    return CN_OK;
}

/* ---- the scan ---- */

static cn_status scan_prop(void *arg, uint64_t prop, cn_slice value_enc, bool is_lob)
{
    struct build_work *bld = arg;
    bool covered = false;
    for (uint32_t i = 0; i < bld->index->n_props; i++) covered |= bld->index->props[i] == prop;
    if (!covered) return CN_OK;
    val_ref value;
    CN_TRY(store_row_value(bld->txn, value_enc, is_lob, &value));
    if (!is_text(&value)) return CN_OK;
    struct doc_row row = {.owner = bld->owner, .doc = bld->doc_next++, .prop = prop};
    bld->doc_left--;
    struct emit_ctx emit = {bld->work, bld->txn, row.doc, KIND_ADD};
    CN_TRY(fts_tokenize_value(&bld->work->tok, &value, emit_record, &emit, &row.tokens));
    return tmp_stream_append(&bld->streams[STREAM_DOCS], (cn_slice){(const uint8_t *)&row, sizeof row});
}

static cn_status scan_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        if (!bld->owner_pending) {
            const cn_status status = fts_owners_next(&bld->owners, &bld->owner);
            if (status == CN_EOF) {
                fts_owners_close(&bld->owners);
                bld->owners_open = false;
                fts_tok_close(&bld->work->tok);
                CN_TRY(tmp_stream_seal(&bld->streams[STREAM_DOCS]));
                bld->phase = BUILD_DOCS;
                return CN_OK;
            }
            CN_TRY(status);
            bld->owner_pending = true;
        }
        // Every covered property of the owner may take a document id.
        if (bld->doc_left < bld->index->n_props) {
            CN_TRY(txn_seq_take(bld->txn, FMT_SEQ_DOCUMENT, bld->index->graph, DOC_BATCH, wait, &bld->doc_next));
            bld->doc_left = DOC_BATCH;
        }
        CN_TRY(store_element_props(bld->txn, &bld->owner, scan_prop, bld));
        bld->owner_pending = false;
    }
    return CN_OK;
}

static cn_status doc_read(struct build_work *bld, struct doc_row *row, bool *eof)
{
    return read_exact(&bld->readers[STREAM_DOCS], (uint8_t *)row, sizeof *row, eof);
}

/* KS_FT_DOC is built directly from the scan's order, which is document order. */
static cn_status docs_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    CN_TRY(tree_open(bld, TREE_DOC, FMT_KS_FT_DOC));
    CN_TRY(reader_new(bld, STREAM_DOCS));
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        struct doc_row row;
        if (!bld->pending) {
            bool eof = false;
            CN_TRY(doc_read(bld, &row, &eof));
            if (eof) {
                CN_TRY(tree_end(bld, TREE_DOC, wait));
                tmp_reader_close(&bld->readers[STREAM_DOCS]);
                bld->reader_open[STREAM_DOCS] = false;
                bld->phase = BUILD_OWNER_FEED;
                return CN_OK;
            }
            const val_ref value = doc_value(bld->work, &row.owner, row.prop, row.tokens);
            struct val_sink_buf sink = {{sink_buf_write}, bld->payload, 0, sizeof bld->payload};
            CN_TRY(val_encode(&value, &sink.sink));
            bld->payload_len = sink.len;
            const cn_slice key = fts_key_doc(bld->key, bld->index, row.doc);
            bld->key_len = (uint32_t)key.len;
            bld->n_docs++;
            bld->n_tokens += row.tokens;
            bld->pending = true;
        }
        CN_TRY(tree_add(bld, TREE_DOC, wait, (cn_slice){bld->key, bld->key_len},
                        (cn_slice){bld->payload, bld->payload_len}, false));
        bld->pending = false;
    }
    return CN_OK;
}

/* KS_FT_OWNER goes through the sorter, because relationships come by source, not by rel_id. */
static cn_status owner_feed_step(struct build_work *bld)
{
    const struct fts_work *work = bld->work;
    if (!work->sorter_open) {
        CN_TRY(build_sorter_open(bld, FTS_KEY_MAX));
        CN_TRY(reader_new(bld, STREAM_DOCS));
    }
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        if (!bld->pending) {
            struct doc_row row;
            bool eof = false;
            CN_TRY(doc_read(bld, &row, &eof));
            if (eof) {
                tmp_reader_close(&bld->readers[STREAM_DOCS]);
                bld->reader_open[STREAM_DOCS] = false;
                bld->at_end = true;
                return CN_OK;
            }
            const cn_slice key = fts_key_owner(bld->key, bld->index, &row.owner, row.prop);
            bld->key_len = (uint32_t)key.len;
            base_wcursor cur = {bld->payload, bld->payload + 8};
            CN_ASSERT(base_wr_u64le(&cur, row.doc));
            bld->payload_len = 8;
            bld->pending = true;
        }
        bool added = false;
        CN_TRY(feed_pending(bld, &added));
        if (!added) return CN_OK;
        bld->pending = false;
    }
    return CN_OK;
}

/* Finishes the sorter after its input has ended, one turn per call. */
static cn_status finish_turn(struct build_work *bld, uint8_t next_phase)
{
    bool ready = false;
    CN_TRY(sort_finish_step(&bld->work->sorter, &ready));
    if (ready) {
        bld->phase = next_phase;
        bld->at_end = false;
    }
    return CN_OK;
}

static cn_status owner_tree_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    CN_TRY(tree_open(bld, TREE_OWNER, FMT_KS_FT_OWNER));
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        if (!bld->pending) {
            CN_TRY(sorted_take(bld, &bld->at_end));
            if (bld->at_end) {
                CN_TRY(tree_end(bld, TREE_OWNER, wait));
                bld->phase = BUILD_TOKENS;
                bld->at_end = false;
                return CN_OK;
            }
            bld->pending = true;
        }
        CN_TRY(tree_add(bld, TREE_OWNER, wait, (cn_slice){bld->key, bld->key_len},
                        (cn_slice){bld->payload, bld->payload_len}, false));
        bld->pending = false;
    }
    return CN_OK;
}

/* ---- postings ---- */

/* A pending row's value: inline in payload, or a temp large value's locator. */
static cn_status row_value(struct build_work *bld, const val_ref *value)
{
    bld->row_lob = value->tag == FMT_TAG_LOB_REF;
    if (bld->row_lob) {
        memcpy(bld->payload, value->u.raw, sizeof(lob_loc));
        bld->payload_len = sizeof(lob_loc);
        return CN_OK;
    }
    struct val_sink_buf sink = {{sink_buf_write}, bld->payload, 0, sizeof bld->payload};
    CN_TRY(val_encode(value, &sink.sink));
    bld->payload_len = sink.len;
    return CN_OK;
}

/* A cut term's row value past the inline limit: a large bytes value of its id and its encoding. */
static cn_status term_large(struct fts_work *work, cn_slice id, const val_ref *term, val_ref *out)
{
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, term, &work->run));
    uint8_t head[1 + 10];
    base_wcursor cur = {head, head + sizeof head};
    CN_ASSERT(fmt_value_head_encode(
        &(struct fmt_value_head){.count = reader.len, .byte_len = reader.len, .tag = FMT_TAG_STRING}, &cur));
    *out = (val_ref){0};
    cn_status status = val_builder_init(&work->build, &work->run, FMT_TAG_BYTES);
    if (status == CN_OK) status = val_builder_append(&work->build, id);
    if (status == CN_OK) status = val_builder_append(&work->build, (cn_slice){head, (size_t)(cur.p - head)});
    if (status == CN_OK) status = copy_into(work, &work->build, term);
    if (status != CN_OK) {
        val_builder_close(&work->build);
        return status;
    }
    return large_finish(work, &work->build, out);
}

/* The record's term is new: its id, and its dictionary row pending. Terms come in the order of their rows. */
static cn_status term_row(struct build_work *bld, struct sch_wait_desc *wait)
{
    struct fts_work *work = bld->work;
    const struct record *rec = &work->rec;
    if (bld->id_left == 0) {
        CN_TRY(txn_seq_take(bld->txn, FMT_SEQ_FT_TERM, bld->index->graph, TERM_BATCH, wait, &bld->id_next));
        bld->id_left = TERM_BATCH;
    }
    const bool cut = rec->payload_kind != PAYLOAD_NONE;
    const uint32_t part = rec->term_len - (cut ? 8 : 0);
    // Only a cut term has this length.
    const bool twin =
        work->term_known && work->group.term_len == rec->term_len && memcmp(work->group.term, rec->key, part) == 0;
    bld->disamb = cut && twin ? bld->disamb + 1 : 0;
    const uint32_t head = (uint32_t)fts_key_prefix(bld->key, FMT_KS_FT_TERM, bld->index).len;
    base_wcursor key = {bld->key + head, bld->key + sizeof bld->key};
    CN_ASSERT(base_wr_bytes(&key, rec->key, part) && (!cut || base_wr_u32be(&key, bld->disamb)));
    bld->key_len = (uint32_t)(key.p - bld->key);

    const val_ref term = record_term(rec);
    base_wcursor cur = {bld->payload, bld->payload + sizeof bld->payload};
    CN_ASSERT(base_wr_u64le(&cur, bld->id_next));
    bld->payload_len = 8;
    bld->row_lob = false;
    const cn_slice id = {bld->payload, 8};
    if (cut && term.tag == FMT_TAG_STRING && fits_inline(FMT_TAG_STRING, term.u.s.len + id.len)) {
        struct val_sink_buf sink = {{sink_buf_write}, bld->payload, 8, sizeof bld->payload};
        CN_TRY(val_encode(&term, &sink.sink));
        bld->payload_len = sink.len;
    } else if (cut) {
        val_ref large;
        CN_TRY(term_large(work, id, &term, &large));
        CN_TRY(row_value(bld, &large));
    }
    bld->row_tree = TREE_TERM;
    bld->pending = true;
    bld->df[0] = bld->id_next++;
    bld->df[1] = 0;
    bld->id_left--;
    term_begin(work);
    return CN_OK;
}

/* The closed (term, document) group's posting pending. */
static cn_status posting_row(struct build_work *bld)
{
    struct fts_work *work = bld->work;
    val_ref value;
    CN_TRY(posting_value(work, &value));
    CN_TRY(row_value(bld, &value));
    bld->key_len = (uint32_t)fts_key_post(bld->key, bld->index, bld->df[0], work->group.doc).len;
    bld->row_tree = TREE_POST;
    bld->pending = true;
    bld->df[1]++;
    work->group_open = false;
    return CN_OK;
}

/* The sorted token records become the dictionary and the postings: term ids are taken in the order of the terms, so
 * both trees get their rows in key order. The document frequencies wait in a stream for the statistics' tree. */
static cn_status postings_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    struct fts_work *work = bld->work;
    if (!bld->stream_open[STREAM_DF]) {
        CN_TRY(tree_open(bld, TREE_TERM, FMT_KS_FT_TERM));
        CN_TRY(tree_open(bld, TREE_POST, FMT_KS_FT_POST));
        CN_TRY(stream_new(bld, STREAM_DF, TMP_FORWARD));
    }
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        if (bld->pending) {
            CN_TRY(tree_add(bld, bld->row_tree, wait, (cn_slice){bld->key, bld->key_len},
                            (cn_slice){bld->payload, bld->payload_len}, bld->row_lob));
            bld->pending = false;
        }
        if (!bld->rec_read && !bld->at_end) {
            CN_TRY(sorted_next(work, &bld->at_end));
            bld->rec_read = !bld->at_end;
        }
        const bool known = !bld->at_end && same_term(work);
        if (work->group_open && (!known || work->rec.doc != work->group.doc)) {
            CN_TRY(posting_row(bld));
            continue;
        }
        if (!known && bld->df[1] != 0) {
            CN_TRY(tmp_stream_append(&bld->streams[STREAM_DF], (cn_slice){(const uint8_t *)bld->df, sizeof bld->df}));
            bld->df[1] = 0;
        }
        if (bld->at_end) {
            if (bld->tree_open[TREE_TERM]) CN_TRY(tree_end(bld, TREE_TERM, wait));
            CN_TRY(tree_end(bld, TREE_POST, wait));
            CN_TRY(tmp_stream_seal(&bld->streams[STREAM_DF]));
            sort_close(&work->sorter);
            work->sorter_open = false;
            bld->phase = BUILD_STATS;
            return CN_OK;
        }
        if (!known) {
            CN_TRY(term_row(bld, wait));
            continue;
        }
        if (!work->group_open) group_begin(work);
        CN_TRY(position_add(work, work->rec.pos));
        bld->rec_read = false;
    }
    return CN_OK;
}

/* A base MERGE_SUM row: the sum and the commit number that it folds, which is the snapshot at which it was counted. */
static cn_status stat_add(struct build_work *bld, struct sch_wait_desc *wait, uint8_t stat, uint64_t term, uint64_t sum)
{
    uint8_t key[FTS_KEY_MAX], value[STAT_VALUE_BYTES] = {FMT_TAG_MERGE_SUM};
    base_wcursor cur = {value + 1, value + sizeof value};
    CN_ASSERT(base_wr_u64le(&cur, sum) && base_wr_u64le(&cur, txn_snapshot(bld->txn)));
    return tree_add(bld, TREE_STAT, wait, fts_key_stat(key, bld->index, stat, term), (cn_slice){value, sizeof value},
                    false);
}

/* KS_FT_STAT: the counters under term 0, then each term's document frequency. */
static cn_status stats_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    CN_TRY(tree_open(bld, TREE_STAT, FMT_KS_FT_STAT));
    CN_TRY(reader_new(bld, STREAM_DF));
    for (; bld->stat_head < 2; bld->stat_head++) {
        const uint64_t sum = bld->stat_head == 0 ? bld->n_docs : bld->n_tokens;
        if (sum != 0) CN_TRY(stat_add(bld, wait, bld->stat_head == 0 ? FMT_FT_STAT_DOCS : FMT_FT_STAT_TOKENS, 0, sum));
    }
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        if (!bld->pending) {
            bool eof = false;
            CN_TRY(read_exact(&bld->readers[STREAM_DF], (uint8_t *)bld->df, sizeof bld->df, &eof));
            if (eof) {
                CN_TRY(tree_end(bld, TREE_STAT, wait));
                bld->phase = BUILD_PUBLISH;
                return CN_OK;
            }
            bld->pending = true;
        }
        CN_TRY(stat_add(bld, wait, FMT_FT_STAT_DF, bld->df[0], bld->df[1]));
        bld->pending = false;
    }
    return CN_OK;
}

cn_status fts_build_open(struct fts_build *build, struct exec_ctx *exec, const struct cat_index *index)
{
    memset(build, 0, sizeof *build);
    struct fts_work *work = nullptr;
    CN_TRY(work_new(index, &exec->run, &work));
    mem_slab slab;
    cn_status status = mem_slab_get(exec->run.runtime, exec->run.account, &slab);
    if (status != CN_OK) {
        work_free(work);
        return status;
    }
    struct build_work *bld = slab.ptr;
    memset(bld, 0, sizeof *bld);
    bld->work = work;
    bld->slab = slab;
    bld->txn = exec->txn;
    bld->index = index;
    ((struct build_state *)(void *)build->state)->bld = bld;
    status = streams_open(work);
    if (status == CN_OK) status = stream_new(bld, STREAM_DOCS, TMP_REWINDABLE);
    if (status == CN_OK) status = fts_owners_open(&bld->owners, bld->txn, &work->run, index);
    bld->owners_open = status == CN_OK;
    if (status != CN_OK) fts_build_close(build);
    return status;
}

cn_status fts_build_step(struct fts_build *build, struct sch_wait_desc *wait, bool *done)
{
    struct build_work *bld = build_of(build);
    *done = false;
    switch (bld->phase) {
    case BUILD_SCAN: return scan_step(bld, wait);
    case BUILD_DOCS: return docs_step(bld, wait);
    case BUILD_OWNER_FEED: return bld->at_end ? finish_turn(bld, BUILD_OWNER_TREE) : owner_feed_step(bld);
    case BUILD_OWNER_TREE: return owner_tree_step(bld, wait);
    case BUILD_TOKENS:
        CN_TRY(reader_new(bld, STREAM_DOCS));
        bld->work->counts = &bld->readers[STREAM_DOCS];
        CN_TRY(records_sort_step(bld->work, bld->txn, bld->index, &bld->work->run));
        if (bld->work->phase == PHASE_WRITE) {
            stream_end(bld, STREAM_DOCS);
            bld->phase = BUILD_POSTINGS;
        }
        return CN_OK;
    case BUILD_POSTINGS: return postings_step(bld, wait);
    case BUILD_STATS: return stats_step(bld, wait);
    case BUILD_PUBLISH:
        CN_TRY(publish(bld));
        bld->phase = BUILD_DONE;
        *done = true;
        return CN_OK;
    default: *done = true; return CN_OK;
    }
}

void fts_build_close(struct fts_build *build)
{
    struct build_work *bld = build_of(build);
    if (bld == nullptr) return;
    if (bld->owners_open) fts_owners_close(&bld->owners);
    for (uint32_t i = 0; i < STREAMS; i++) stream_end(bld, i);
    // An abort that would wait leaves its pages to the rollback, which reclaims everything staged under the transaction
    // as owner.
    struct sch_wait_desc wait = {0};
    for (uint32_t i = 0; i < TREES; i++)
        if (bld->tree_open[i]) (void)store_tree_build_abort(&bld->trees[i], &wait);
    const struct run_ctx run = bld->work->run;
    work_free(bld->work);
    mem_slab_put(run.runtime, run.account, bld->slab);
    memset(build, 0, sizeof *build);
}

static const struct store_index_ops fts_ops = {
    .prepare = fts_prepare, .on_change = fts_on_change, .flush_step = fts_flush_step, .stmt_drop = fts_stmt_drop};

cn_status fts_register(struct exec_funcs *funcs)
{
    // The maintenance table belongs to the process, and the procedures to each database.
    static bool ops_set;
    if (!ops_set) {
        CN_TRY(store_index_ops_set(CAT_INDEX_FTS, &fts_ops));
        exec_index_kind_set(CAT_INDEX_FTS, &fts_index_kind);
    }
    ops_set = true;
    return fts_search_register(funcs);
}
