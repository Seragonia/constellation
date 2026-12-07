/* The full-text index's maintenance inside a statement: on_change turns each text change into token records in a
 * temp stream and writes the document rows; flush_step sorts the records and writes postings and frequencies. Builds
 * over existing data make the same records and postings, and bulk-build the index's trees from them. */
#include "fts_internal.h"

#include "bt.h"
#include "exec.h"
#include "mem.h"
#include "sort.h"
#include "store.h"
#include "txn.h"

enum : uint32_t {
    TERM_INLINE_MAX = FMT_KEY_CUT_PREFIX,
    /* term key form, document, kind and position */
    RECORD_KEY_MAX = FMT_KEY_CUT_PREFIX + 2 + FMT_KEY_HASH_BYTES + 8 + 8 + 1 + 8,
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
    uint8_t kind;
    uint8_t payload_kind;
    uint8_t payload[FMT_INLINE_VALUE_MAX];
    uint32_t payload_len;
};

/* In one slab of the statement's account, from the first change to stmt_drop. */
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
    struct record rec, group; /* group: the first record of the current (term, document) group */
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

/* Drops every temp large value the lob list names, then both streams. */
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
    uint64_t doc;
    uint8_t kind;
};

/* Reads value through the copy buffer into builder (one that is open), the value of every large copy here. */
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

/* A large value built in builder, listed for the drop at the flush's end. */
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

/* A copy of a temp large term the tokenizer is about to drop. */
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

/* The term's sort form: the term and 0x00 up to 400 bytes, else its first 400 bytes, 0xFF 0xFF, the key hash and an
 * FNV-1a of the whole term (no token holds 0x00 or 0xFF, so neither form is a prefix of another). The second hash
 * keeps terms apart when the key hash is replaced by a constant; the dictionary compares whole terms anyway. */
static cn_status term_form(struct fts_work *work, const val_ref *token, base_wcursor *cur)
{
    struct fmt_hash_state hash = {0};
    static const uint8_t no_key[FMT_KEY_HASH_BYTES] = {0};
    uint8_t digest[FMT_KEY_HASH_BYTES] = {0};
    uint64_t fnv = 0xCBF29CE484222325ull;
    if (token->tag == FMT_TAG_STRING && token->u.s.len <= TERM_INLINE_MAX) {
        CN_ASSERT(base_wr_bytes(cur, token->u.s.ptr, token->u.s.len) && base_wr_u8(cur, 0));
        return CN_OK;
    }
    if (token->tag == FMT_TAG_STRING) {
        fmt_key_hash(no_key, &hash, token->u.s, true, digest);
        fnv = fnv_step(fnv, token->u.s);
        CN_ASSERT(base_wr_bytes(cur, token->u.s.ptr, TERM_INLINE_MAX));
    } else {
        // A large term is longer than one copy buffer, so its first read holds the cut prefix.
        struct val_reader reader;
        CN_TRY(val_reader_open(&reader, token, &work->run));
        memset(work->copy, 0, sizeof work->copy);
        for (bool first = true;; first = false) {
            uint32_t got = 0;
            cn_status status = val_reader_read(&reader, work->copy, COPY_BYTES, &got);
            if (status != CN_OK && status != CN_EOF) return status;
            if (first) CN_ASSERT(base_wr_bytes(cur, work->copy, TERM_INLINE_MAX));
            fmt_key_hash(no_key, &hash, (cn_slice){work->copy, got}, status == CN_EOF, digest);
            fnv = fnv_step(fnv, (cn_slice){work->copy, got});
            if (status == CN_EOF) break;
        }
    }
    CN_ASSERT(base_wr_u8(cur, 0xFF) && base_wr_u8(cur, 0xFF) && base_wr_bytes(cur, digest, sizeof digest) &&
              base_wr_u64be(cur, fnv));
    return CN_OK;
}

/* Record: key length u16, key, payload kind u8, payload length u16, payload. */
static cn_status emit_record(void *arg, const val_ref *token, uint64_t pos)
{
    struct emit_ctx *emit = arg;
    struct fts_work *work = emit->work;
    uint8_t *buf = work->staging;
    base_wcursor cur = {buf + 2, buf + sizeof work->staging};
    CN_TRY(term_form(work, token, &cur));
    CN_ASSERT(base_wr_u64be(&cur, emit->doc) && base_wr_u8(&cur, emit->kind) && base_wr_u64be(&cur, pos));
    uint32_t key_len = (uint32_t)(cur.p - buf - 2);
    buf[0] = (uint8_t)(key_len >> 8);
    buf[1] = (uint8_t)key_len;
    // A cut term's whole text rides along: the dictionary finds its id by the whole term.
    bool cut = token->tag != FMT_TAG_STRING || token->u.s.len > TERM_INLINE_MAX;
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

/* The old document of (owner, prop) and its token count, read before any install of this change. */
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

/* The KS_FT_DOC value: owner value, prop and token count, as a bytes value in staging. */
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

/* CN_ERR_INDEX_VERSION in the statement's error, naming the index by the first bytes of its name. */
static cn_status version_refuse(struct txn *txn, const struct cat_index *index, const struct run_ctx *ctx)
{
    struct name_sink name = {.sink = {name_write}};
    const cn_status named = store_name_get(txn, FMT_NAME_SCHEMA, index->id, &name.sink);
    if (named != CN_OK && named != CN_ERR_ENTITY_NOT_FOUND) return named;
    base_error_set(ctx->error, CN_ERR_INDEX_VERSION, 0, "the full-text index has another tokenizer or format version");
    base_error_set_diag(ctx->error, CN_DIAG_OTHER, (cn_slice){name.bytes, name.n});
    return CN_ERR_INDEX_VERSION;
}

/* Step 0 tokenizes; steps 1 to 5 are the installs, each made once across CN_WAIT. */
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
            struct emit_ctx emit = {work, work->old_doc, KIND_DEL};
            CN_TRY(fts_tokenize_value(&work->tok, old_v, emit_record, &emit, &count));
        }
        if (new_doc != 0) {
            struct emit_ctx emit = {work, new_doc, KIND_ADD};
            CN_TRY(fts_tokenize_value(&work->tok, new_v, emit_record, &emit, &work->new_count));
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
            if (had != has) CN_TRY(store_add(txn, wst, wait, fts_key_stat(key, index, FTS_STAT_DOCS, 0), has ? 1 : -1));
            break;
        default:
            if (work->new_count != work->old_count)
                CN_TRY(store_add(txn, wst, wait, fts_key_stat(key, index, FTS_STAT_TOKENS, 0),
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

/* The next record of the stream into rec, as its sorter key and payload. */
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
    return end ? CN_ERR_CORRUPT_TEMP : CN_OK;
}

static cn_status sorter_open(struct fts_work *work, const struct run_ctx *ctx)
{
    work->flush_run = *ctx;
    work->rec_pending = work->at_end = work->term_known = work->group_open = false;
    work->write_step = 0;
    const struct sort_spec spec = {.slabs = SORT_SLABS_MIN, .prefix_len = RECORD_KEY_MAX, .limit = UINT64_MAX};
    CN_TRY(tmp_stream_seal(&work->records));
    CN_TRY(tmp_reader_open(&work->records, &work->reader));
    work->reader_open = true;
    CN_TRY(sort_open(&work->sorter, &work->flush_run, &spec));
    work->sorter_open = true;
    return CN_OK;
}

/* One sorted record: its key splits into the term form, document, kind and position. */
static cn_status sorted_next(struct fts_work *work, bool *eof)
{
    cn_slice key, payload;
    cn_status status = sort_next(&work->sorter, &key, &payload);
    *eof = status == CN_EOF;
    if (*eof) return CN_OK;
    CN_TRY(status);
    struct record *rec = &work->rec;
    if (key.len < 17 || key.len > RECORD_KEY_MAX || payload.len < 1 || payload.len - 1 > sizeof rec->payload)
        return CN_ERR_CORRUPT_TEMP;
    memcpy(rec->key, key.ptr, key.len);
    rec->key_len = (uint32_t)key.len;
    rec->term_len = rec->key_len - 17;
    base_cursor cur = {key.ptr + rec->term_len, key.ptr + key.len};
    CN_ASSERT(base_rd_u64be(&cur, &rec->doc) && base_rd_u8(&cur, &rec->kind) && base_rd_u64be(&cur, &rec->pos));
    rec->payload_kind = payload.ptr[0];
    rec->payload_len = (uint32_t)payload.len - 1;
    memcpy(rec->payload, payload.ptr + 1, rec->payload_len);
    return CN_OK;
}

static bool same_term(const struct record *left, const struct record *right)
{
    return left->term_len == right->term_len && memcmp(left->key, right->key, left->term_len) == 0;
}

/* The group's term as a value: the key form without its 0x00, or the whole term its payload carries. */
static val_ref group_term(const struct record *rec)
{
    if (rec->payload_kind == PAYLOAD_NONE)
        return (val_ref){.tag = FMT_TAG_STRING, .u.s = {rec->key, rec->term_len - 1}};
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

/* Whether a value of tag with len content bytes is inline. */
static bool fits_inline(uint8_t tag, size_t len)
{
    uint8_t head[16];
    base_wcursor cur = {head, head + sizeof head};
    CN_ASSERT(fmt_value_head_encode(&(struct fmt_value_head){.count = len, .byte_len = len, .tag = tag}, &cur));
    return (size_t)(cur.p - head) + len <= FMT_INLINE_VALUE_MAX;
}

/* The large posting: head, the spilled positions, then the buffered ones. */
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

/* The posting of the closed add-only group: tf and position count, then the delta-coded positions. */
static cn_status posting_value(struct fts_work *work, val_ref *out)
{
    uint8_t *buf = work->staging;
    base_wcursor cur = {buf, buf + sizeof work->staging};
    const struct fmt_posting_head head = {.tf = work->positions_n, .position_count = work->positions_n};
    CN_ASSERT(fmt_posting_head_encode(&head, &cur));
    if (work->posting_lob) {
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->u.raw, &work->posting, sizeof work->posting);
        return CN_OK;
    }
    const size_t head_len = (size_t)(cur.p - buf);
    if (work->spilling || !fits_inline(FMT_TAG_BYTES, head_len + work->positions_len)) {
        // Large postings need store to accept large values; the bytes are complete for when it does.
        CN_TRY(posting_large(work, (cn_slice){buf, head_len}, out));
        memcpy(&work->posting, out->u.raw, sizeof work->posting);
        work->posting_lob = true;
        return CN_OK;
    }
    CN_ASSERT(base_wr_bytes(&cur, work->positions, work->positions_len));
    *out = (val_ref){.tag = FMT_TAG_BYTES, .u.s = {buf, (size_t)(cur.p - buf)}};
    return CN_OK;
}

/* Writes of the closed (term, document) group, made once each across CN_WAIT: the posting or its tombstone, then the
 * document frequency. */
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
            CN_TRY(posting_value(work, &value));
            CN_TRY(store_put(txn, wst, wait, fts_key_post(key, index, work->term_id, work->group.doc), &value));
        } else {
            CN_TRY(store_del(txn, wst, wait, fts_key_post(key, index, work->term_id, work->group.doc)));
        }
        memset(wst, 0, sizeof *wst);
        work->write_step = 1;
    }
    CN_TRY(store_add(txn, wst, wait, fts_key_stat(key, index, FTS_STAT_DF, work->term_id), adds ? 1 : -1));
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

/* Takes rec into the open group, or closes the group and opens one at rec. */
static cn_status write_record(struct fts_work *work, struct txn *txn, const struct cat_index *index,
                              struct store_wstate *wst, struct sch_wait_desc *wait)
{
    const struct record *rec = &work->rec;
    bool same_group = work->group_open && same_term(rec, &work->group) && rec->doc == work->group.doc;
    if (work->group_open && !same_group) {
        CN_TRY(group_close(work, txn, index, wst, wait));
        work->group_open = false;
    }
    if (!work->group_open) {
        if (!work->term_known || !same_term(rec, &work->group)) {
            // A new term: its id once per term, interned when new.
            val_ref term = group_term(rec);
            CN_TRY(store_intern_n(txn, wst, wait, FMT_KS_FT_TERM, 0, index->graph, index->key_index, &term, 1,
                                  &work->term_id));
            memset(wst, 0, sizeof *wst);
            work->term_known = true;
        }
        work->group = *rec;
        work->group_open = true;
        work->posting_dead = work->posting_lob = false;
        work->positions_n = work->positions_len = 0;
    }
    if (rec->kind == KIND_DEL)
        work->posting_dead = true;
    else
        CN_TRY(position_add(work, rec->pos));
    return CN_OK;
}

/* One turn of sorting the token records with ctx's grant; PHASE_WRITE when sorted_next may be called. */
static cn_status records_sort_step(struct fts_work *work, const struct run_ctx *ctx)
{
    switch (work->phase) {
    case PHASE_IDLE:
        CN_TRY(sorter_open(work, ctx));
        work->phase = PHASE_FEED;
        return CN_OK;
    case PHASE_FEED:
    case PHASE_SPILL: {
        if (work->phase == PHASE_SPILL) {
            bool spilled = false;
            CN_TRY(sort_spill_step(&work->sorter, &spilled));
            if (!spilled) return CN_OK;
            work->phase = PHASE_FEED;
        } else {
            bool eof = false;
            CN_TRY(stream_next(work, &eof));
            if (eof) {
                work->phase = PHASE_FINISH;
                return CN_OK;
            }
        }
        struct record *rec = &work->rec;
        uint8_t payload[1 + sizeof rec->payload];
        payload[0] = rec->payload_kind;
        memcpy(payload + 1, rec->payload, rec->payload_len);
        bool stored = false;
        CN_TRY(sort_add(&work->sorter, rec->key, rec->key_len, 0, payload, rec->payload_len + 1, &stored));
        if (!stored) work->phase = PHASE_SPILL;
        return CN_OK;
    }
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
    if (work->phase != PHASE_WRITE) return records_sort_step(work, ctx);
    // PHASE_WRITE: a record read before a CN_WAIT is written again before the next one is read.
    if (!work->rec_pending && !work->at_end) {
        CN_TRY(sorted_next(work, &work->at_end));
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
    BUILD_GROUPS,
    BUILD_INTERN,
    BUILD_POST_FEED,
    BUILD_POST_TREE,
    BUILD_PUBLISH,
    BUILD_DONE,
};
enum : uint32_t { TREE_DOC, TREE_OWNER, TREE_POST, TREE_STAT, TREES };
enum : uint32_t { STREAM_DOCS, STREAM_TERMS, STREAM_GROUPS, STREAM_IDS, STREAMS };
enum : uint32_t {
    DOC_BATCH = 256,
    STEP_ITEMS = 256,
    /* a sorter record of the build: kind u8 and an inline value encoding or a temp large value's locator */
    BUILD_PAYLOAD_MAX = 1 + FMT_INLINE_VALUE_MAX,
    STAT_VALUE_BYTES = 17,
};
enum : uint8_t { VALUE_INLINE = 0, VALUE_LOB = 1 };

/* One indexed value of the scan, in scan order: a temp record of this build only. */
struct doc_row {
    struct store_owner owner;
    uint64_t doc, prop, tokens;
};

/* In a slab of the build's account; the token work is a second one. */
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
    uint64_t n_docs, n_tokens, n_terms;
    uint64_t row_term, term_id, df; /* the KS_FT_POST drain: the pending row's term, the open term and its count */
    uint64_t id_ordinal, id;        /* the last term id read back, by term ordinal */
    uint32_t key_len, payload_len;
    uint8_t phase, stat_head;
    bool owners_open, owner_pending, pending, spilling, at_end, stat_due;
    bool stream_open[STREAMS], reader_open[STREAMS], tree_open[TREES];
    uint8_t key[FTS_KEY_MAX];
    uint8_t payload[BUILD_PAYLOAD_MAX];
    uint8_t term[FMT_INLINE_VALUE_MAX];
    struct store_wstate wst;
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

/* A tree without rows is given back: there is nothing to publish, the first write makes the keyspace's entries. */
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

/* The pending record into the sorter: false while a full run area spills, one turn per call. */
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
    const struct sort_spec spec = {.slabs = SORT_SLABS_MIN, .prefix_len = prefix_len, .limit = UINT64_MAX};
    CN_TRY(sort_open(&work->sorter, &work->run, &spec));
    work->sorter_open = true;
    bld->pending = bld->spilling = bld->at_end = false;
    return CN_OK;
}

/* One sorted record into key and payload; *eof at the end, where the drained sorter is closed. */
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
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    if (is_lob) {
        lob_loc loc;
        CN_TRY(store_row_lob(bld->txn, value_enc, &loc));
        memcpy(value.u.raw, &loc, sizeof loc);
    } else {
        base_cursor cur = {value_enc.ptr, value_enc.ptr + value_enc.len};
        if (!val_decode(&cur, &value) || cur.p != cur.end) return CN_ERR_CORRUPT_PAGE;
    }
    if (!is_text(&value)) return CN_OK;
    struct doc_row row = {.owner = bld->owner, .doc = bld->doc_next++, .prop = prop};
    bld->doc_left--;
    struct emit_ctx emit = {bld->work, row.doc, KIND_ADD};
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

/* KS_FT_DOC straight from the scan's order, which is document order. */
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

/* KS_FT_OWNER through the sorter: relationships come by source, not by rel_id. */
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
                stream_end(bld, STREAM_DOCS);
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

/* Finishes the sorter after its input ended, one turn per call. */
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

/* The closed (term, document) group as (term ordinal, document, kind, length u16, value). */
static cn_status group_emit(struct build_work *bld)
{
    struct fts_work *work = bld->work;
    val_ref value;
    CN_TRY(posting_value(work, &value));
    uint8_t head[19];
    base_wcursor cur = {head, head + sizeof head};
    cn_slice bytes = {value.u.raw, sizeof(lob_loc)};
    uint8_t kind = VALUE_LOB;
    if (value.tag != FMT_TAG_LOB_REF) {
        struct val_sink_buf sink = {{sink_buf_write}, bld->payload, 0, sizeof bld->payload};
        CN_TRY(val_encode(&value, &sink.sink));
        bytes = (cn_slice){bld->payload, sink.len};
        kind = VALUE_INLINE;
    }
    CN_ASSERT(base_wr_u64le(&cur, bld->n_terms - 1) && base_wr_u64le(&cur, work->group.doc) && base_wr_u8(&cur, kind) &&
              base_wr_u16le(&cur, (uint16_t)bytes.len));
    CN_TRY(tmp_stream_append(&bld->streams[STREAM_GROUPS], (cn_slice){head, sizeof head}));
    return tmp_stream_append(&bld->streams[STREAM_GROUPS], bytes);
}

/* A new term, in sort order: its tag u8, length u16 and the string or the temp large value's locator. */
static cn_status term_emit(struct build_work *bld, const struct record *rec)
{
    const val_ref term = group_term(rec);
    const cn_slice bytes = term.tag == FMT_TAG_STRING ? term.u.s : (cn_slice){term.u.raw, sizeof(lob_loc)};
    const uint8_t head[3] = {term.tag, (uint8_t)bytes.len, (uint8_t)(bytes.len >> 8)};
    CN_TRY(tmp_stream_append(&bld->streams[STREAM_TERMS], (cn_slice){head, sizeof head}));
    CN_TRY(tmp_stream_append(&bld->streams[STREAM_TERMS], bytes));
    bld->n_terms++;
    return CN_OK;
}

/* The sorted token records become the term list and the postings by term ordinal; nothing here waits. */
static cn_status groups_step(struct build_work *bld)
{
    struct fts_work *work = bld->work;
    if (!bld->stream_open[STREAM_TERMS]) {
        CN_TRY(stream_new(bld, STREAM_TERMS, TMP_REWINDABLE));
        CN_TRY(stream_new(bld, STREAM_GROUPS, TMP_FORWARD));
    }
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        bool eof = false;
        CN_TRY(sorted_next(work, &eof));
        const struct record *rec = &work->rec;
        const bool same_group = !eof && work->group_open && same_term(rec, &work->group) && rec->doc == work->group.doc;
        if (work->group_open && !same_group) {
            CN_TRY(group_emit(bld));
            work->group_open = false;
        }
        if (eof) {
            sort_close(&work->sorter);
            work->sorter_open = false;
            work->phase = PHASE_IDLE;
            CN_TRY(tmp_stream_seal(&bld->streams[STREAM_TERMS]));
            CN_TRY(tmp_stream_seal(&bld->streams[STREAM_GROUPS]));
            bld->phase = BUILD_INTERN;
            return CN_OK;
        }
        if (!work->group_open) {
            if (!work->term_known || !same_term(rec, &work->group)) CN_TRY(term_emit(bld, rec));
            work->term_known = true;
            work->group = *rec;
            work->group_open = true;
            work->posting_lob = false;
            work->positions_n = work->positions_len = 0;
        }
        CN_TRY(position_add(work, rec->pos));
    }
    return CN_OK;
}

/* store_intern_each reads the terms in order from the start on every pass, so the ids start again with it. */
static cn_status term_entry(void *arg, uint64_t idx, val_ref *out)
{
    struct build_work *bld = arg;
    if (idx == 0) {
        stream_end(bld, STREAM_IDS);
        CN_TRY(stream_new(bld, STREAM_IDS, TMP_FORWARD));
        if (bld->reader_open[STREAM_TERMS]) CN_TRY(tmp_stream_rewind(&bld->readers[STREAM_TERMS]));
        CN_TRY(reader_new(bld, STREAM_TERMS));
    }
    uint8_t head[3];
    bool eof = false;
    CN_TRY(read_exact(&bld->readers[STREAM_TERMS], head, sizeof head, &eof));
    const uint32_t len = (uint32_t)head[1] | (uint32_t)head[2] << 8;
    const bool lob = head[0] == FMT_TAG_LOB_REF;
    if (eof || len > sizeof bld->term || (lob ? len != sizeof(lob_loc) : head[0] != FMT_TAG_STRING))
        return CN_ERR_CORRUPT_TEMP;
    CN_TRY(read_exact(&bld->readers[STREAM_TERMS], bld->term, len, &eof));
    if (eof) return CN_ERR_CORRUPT_TEMP;
    *out = (val_ref){.tag = head[0], .u.s = {bld->term, len}};
    if (lob) memcpy(out->u.raw, bld->term, sizeof(lob_loc));
    return CN_OK;
}

static cn_status term_id(void *arg, uint64_t, uint64_t id)
{
    struct build_work *bld = arg;
    uint8_t bytes[8];
    base_wcursor cur = {bytes, bytes + sizeof bytes};
    CN_ASSERT(base_wr_u64le(&cur, id));
    return tmp_stream_append(&bld->streams[STREAM_IDS], (cn_slice){bytes, sizeof bytes});
}

static cn_status intern_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    if (bld->n_terms != 0) {
        CN_TRY(store_intern_each(bld->txn, &bld->wst, wait, FMT_KS_FT_TERM, 0, bld->index->graph, bld->index->key_index,
                                 bld->n_terms, term_entry, term_id, bld));
        memset(&bld->wst, 0, sizeof bld->wst);
        CN_TRY(tmp_stream_seal(&bld->streams[STREAM_IDS]));
    }
    stream_end(bld, STREAM_TERMS);
    bld->id_ordinal = UINT64_MAX;
    bld->phase = BUILD_POST_FEED;
    return CN_OK;
}

/* Each posting under its term's id: the ids stream holds one id per term ordinal, read forward with the groups. */
static cn_status post_feed_step(struct build_work *bld)
{
    const struct fts_work *work = bld->work;
    if (bld->n_terms == 0) {
        stream_end(bld, STREAM_GROUPS);
        bld->phase = BUILD_POST_TREE;
        bld->at_end = true;
        return CN_OK;
    }
    if (!work->sorter_open) {
        CN_TRY(build_sorter_open(bld, FTS_KEY_MAX));
        CN_TRY(reader_new(bld, STREAM_GROUPS));
        CN_TRY(reader_new(bld, STREAM_IDS));
    }
    if (bld->at_end) return finish_turn(bld, BUILD_POST_TREE);
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        if (!bld->pending) {
            uint8_t head[19];
            bool eof = false;
            CN_TRY(read_exact(&bld->readers[STREAM_GROUPS], head, sizeof head, &eof));
            if (eof) {
                stream_end(bld, STREAM_GROUPS);
                stream_end(bld, STREAM_IDS);
                bld->at_end = true;
                return CN_OK;
            }
            base_cursor cur = {head, head + sizeof head};
            uint64_t ordinal = 0, doc = 0;
            uint16_t len = 0;
            CN_ASSERT(base_rd_u64le(&cur, &ordinal) && base_rd_u64le(&cur, &doc) &&
                      base_rd_u8(&cur, &bld->payload[0]) && base_rd_u16le(&cur, &len));
            if (len > sizeof bld->payload - 1 || ordinal >= bld->n_terms) return CN_ERR_CORRUPT_TEMP;
            CN_TRY(read_exact(&bld->readers[STREAM_GROUPS], bld->payload + 1, len, &eof));
            if (eof) return CN_ERR_CORRUPT_TEMP;
            while (bld->id_ordinal != ordinal) {
                uint8_t id[8];
                CN_TRY(read_exact(&bld->readers[STREAM_IDS], id, sizeof id, &eof));
                if (eof) return CN_ERR_CORRUPT_TEMP;
                base_cursor id_cur = {id, id + sizeof id};
                CN_ASSERT(base_rd_u64le(&id_cur, &bld->id));
                bld->id_ordinal++;
            }
            bld->key_len = (uint32_t)fts_key_post(bld->key, bld->index, bld->id, doc).len;
            bld->payload_len = 1u + len;
            bld->pending = true;
        }
        bool added = false;
        CN_TRY(feed_pending(bld, &added));
        if (!added) return CN_OK;
        bld->pending = false;
    }
    return CN_OK;
}

/* A base MERGE_SUM row: the sum and the commit number it folds, the snapshot it was counted at. */
static cn_status stat_add(struct build_work *bld, struct sch_wait_desc *wait, uint8_t stat, uint64_t term, uint64_t sum)
{
    uint8_t key[FTS_KEY_MAX], value[STAT_VALUE_BYTES] = {FMT_TAG_MERGE_SUM};
    base_wcursor cur = {value + 1, value + sizeof value};
    CN_ASSERT(base_wr_u64le(&cur, sum) && base_wr_u64le(&cur, txn_snapshot(bld->txn)));
    return tree_add(bld, TREE_STAT, wait, fts_key_stat(key, bld->index, stat, term), (cn_slice){value, sizeof value},
                    false);
}

/* KS_FT_POST in (term id, document) order and KS_FT_STAT beside it: the counters under term 0, then each term's
 * document frequency as its postings pass. */
static cn_status post_tree_step(struct build_work *bld, struct sch_wait_desc *wait)
{
    CN_TRY(tree_open(bld, TREE_POST, FMT_KS_FT_POST));
    CN_TRY(tree_open(bld, TREE_STAT, FMT_KS_FT_STAT));
    for (; bld->stat_head < 2; bld->stat_head++) {
        const uint64_t sum = bld->stat_head == 0 ? bld->n_docs : bld->n_tokens;
        if (sum != 0) CN_TRY(stat_add(bld, wait, bld->stat_head == 0 ? FTS_STAT_DOCS : FTS_STAT_TOKENS, 0, sum));
    }
    for (uint32_t item = 0; item < STEP_ITEMS; item++) {
        if (!bld->pending && !bld->at_end) {
            CN_TRY(sorted_take(bld, &bld->at_end));
            if (!bld->at_end) {
                // The key is tag, graph, index, then the term id.
                base_cursor cur = {bld->key + 18, bld->key + bld->key_len};
                if (!base_rd_u64be(&cur, &bld->row_term)) return CN_ERR_CORRUPT_TEMP;
                bld->pending = true;
            }
            bld->stat_due = bld->df != 0 && (bld->at_end || bld->row_term != bld->term_id);
        }
        if (bld->stat_due) {
            CN_TRY(stat_add(bld, wait, FTS_STAT_DF, bld->term_id, bld->df));
            bld->stat_due = false;
            bld->df = 0;
        }
        if (bld->at_end) {
            if (bld->tree_open[TREE_POST]) CN_TRY(tree_end(bld, TREE_POST, wait));
            CN_TRY(tree_end(bld, TREE_STAT, wait));
            bld->phase = BUILD_PUBLISH;
            return CN_OK;
        }
        const bool lob = bld->payload[0] == VALUE_LOB;
        CN_TRY(tree_add(bld, TREE_POST, wait, (cn_slice){bld->key, bld->key_len},
                        (cn_slice){bld->payload + 1, bld->payload_len - 1}, lob));
        bld->pending = false;
        bld->term_id = bld->row_term;
        bld->df++;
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
        CN_TRY(records_sort_step(bld->work, &bld->work->run));
        if (bld->work->phase == PHASE_WRITE) bld->phase = BUILD_GROUPS;
        return CN_OK;
    case BUILD_GROUPS: return groups_step(bld);
    case BUILD_INTERN: return intern_step(bld, wait);
    case BUILD_POST_FEED: return post_feed_step(bld);
    case BUILD_POST_TREE: return post_tree_step(bld, wait);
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
    // An abort that would wait leaves its pages to the rollback, which reclaims the transaction's staging owner.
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
    // The maintenance table is the process's, the procedures each database's.
    static bool ops_set;
    if (!ops_set) {
        CN_TRY(store_index_ops_set(CAT_INDEX_FTS, &fts_ops));
        exec_index_kind_set(CAT_INDEX_FTS, &fts_index_kind);
    }
    ops_set = true;
    return fts_search_register(funcs);
}
