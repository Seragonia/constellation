/* The quad pass. The terms of every quad source go to the names sorter as term keys with the place of their quad
 * (sequence, slot s p o g). Each distinct term is turned into its RDF value once: an IRI as it is, a blank node label
 * into a new blank node id (the scope of the label is its source), and a literal into the term that a SPARQL constant
 * of it would be. The values are interned in one batch into the term dictionary of the graph. The occurrences are
 * joined with their ids and sorted by place, and each quad is put through the store. A quad that is already in the
 * graph, or that is twice in the input, counts as a duplicate. */
#include <string.h>

#include "ld_internal.h"
#include "val.h"

enum : uint32_t { Q_OPEN = 0, Q_PARSE, Q_VALUES, Q_INTERN, Q_JOIN, Q_SORT, Q_WRITE };
enum : uint8_t { TERM_IRI = 1, TERM_BLANK, TERM_LITERAL, TERM_LONG };
enum : uint64_t { BLANK_BLOCK = 4096 };

/* The text of a cell: a string, an IRI or a blank node label; null gives an empty slice. */
static cn_status cell_text(struct ld_state *st, const val_ref *value, cn_slice *out)
{
    if (value->tag == FMT_TAG_NULL) {
        *out = (cn_slice){nullptr, 0};
        return CN_OK;
    }
    if (value->tag != FMT_TAG_IRI && value->tag != FMT_TAG_STRING && value->tag != FMT_TAG_BYTES)
        return ld_fail(st, CN_ERR_INTERNAL, "the RDF reader gave a term of another type");
    *out = value->u.s;
    return CN_OK;
}

static uint32_t put_text(uint8_t *at, cn_slice text)
{
    if (text.len != 0) memcpy(at, text.ptr, text.len);
    return (uint32_t)text.len;
}

/* A copy of a large value that the loader owns. The reader's large values live only as long as their batch, and those
 * of a function only as long as the statement step. The loader drops the copy once the term is interned. */
cn_status ld_lob_copy(struct ld_state *st, const val_ref *value, lob_loc *out)
{
    lob_loc from;
    memcpy(&from, value->u.raw, sizeof from);
    struct val_builder builder;
    cn_status status = val_builder_init_encoded(&builder, &st->exec->run, from.lob.inner_tag);
    uint8_t piece[2048];
    for (uint64_t off = 0; status == CN_OK && off < from.lob.len;) {
        uint32_t got = 0;
        status = lob_read(st->exec->run.pool, nullptr, &from, off, piece, sizeof piece, &got);
        if (status == CN_OK && got == 0) status = CN_ERR_CORRUPT_TEMP;
        if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){piece, got});
        off += got;
    }
    val_ref copy = {0};
    if (status == CN_OK) status = val_builder_finish(&builder, &copy);
    if (status == CN_OK && copy.tag != FMT_TAG_LOB_REF) status = CN_ERR_INTERNAL;
    if (status == CN_OK) memcpy(out, copy.u.raw, sizeof *out);
    val_builder_close(&builder);
    return status;
}

/* One part of a long term's key: its length, then its value encoding or, for a large part, the tag and the locator of
 * the loader's copy. A null part has length 0. */
static cn_status long_part(struct ld_state *st, const val_ref *value, uint8_t *key, uint32_t *len)
{
    uint8_t *at = key + *len + 4;
    uint32_t n = 0;
    if (value->tag != FMT_TAG_NULL) {
        CN_TRY(ld_encode_value(st, value, at, FMT_INLINE_VALUE_MAX, &n));
        if (at[0] == FMT_TAG_LOB_REF) st->long_terms = true;
    }
    base_put_be32(key + *len, n);
    *len += 4 + n;
    return CN_OK;
}

/* The parts of a long term's key: the term, its datatype and its language tag. */
static cn_status long_parts(const uint8_t *key, uint32_t len, val_ref parts[3])
{
    uint32_t at = 1 + 8 + 1;
    for (uint32_t i = 0; i < 3; i++) {
        if (len - at < 4) return CN_ERR_CORRUPT_TEMP;
        const uint32_t n = base_be32(key + at);
        at += 4;
        if (n > len - at) return CN_ERR_CORRUPT_TEMP;
        parts[i] = (val_ref){.tag = FMT_TAG_NULL};
        if (n == 1 + sizeof(lob_loc) && key[at] == FMT_TAG_LOB_REF) {
            parts[i].tag = FMT_TAG_LOB_REF;
            memcpy(parts[i].u.raw, key + at + 1, sizeof(lob_loc));
        } else if (n != 0) {
            base_cursor cur = {key + at, key + at + n};
            if (!val_decode(&cur, &parts[i]) || cur.p != cur.end) return CN_ERR_CORRUPT_TEMP;
        }
        at += n;
    }
    return at == len ? CN_OK : CN_ERR_CORRUPT_TEMP;
}

/* Writes a blank node label held in a large value into the key. Beyond LABEL_ROOM bytes, the key holds the first bytes
 * of the label, its length and its 128-bit SipHash, as a dictionary key cut after its prefix does. */
enum : uint32_t { LABEL_ROOM = SORT_RECORD_MAX - 1024 };
static cn_status long_label(struct ld_state *st, const val_ref *value, uint8_t *key, uint32_t *len)
{
    static const uint8_t seed[16] = {'c', 'n', '-', 'b', 'l', 'a', 'n', 'k'};
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, value, &st->exec->run));
    const bool cut = reader.len > LABEL_ROOM;
    const uint32_t keep = cut ? LABEL_ROOM - 24 : (uint32_t)reader.len;
    base_siphash hash;
    base_siphash_init(&hash, seed, 2, 4, true);
    uint8_t *at = key + *len;
    uint64_t done = 0;
    for (;;) {
        uint32_t got = 0;
        uint8_t *dst = done < keep ? at + done : at + keep;
        const uint32_t cap = done < keep ? keep - (uint32_t)done : 24;
        const cn_status status = val_reader_read(&reader, dst, cap, &got);
        if (status == CN_EOF) break;
        CN_TRY(status);
        base_siphash_update(&hash, dst, got);
        done += got;
    }
    *len += keep;
    if (cut) {
        uint64_t high = 0;
        const uint64_t low = base_siphash_final(&hash, &high);
        base_put_le64(key + *len, done);
        base_put_le64(key + *len + 8, low);
        base_put_le64(key + *len + 16, high);
        *len += 24;
    }
    return CN_OK;
}

/* One quad row: the key of each of its terms goes to the sorter with its place. The key of a literal holds its lexical
 * form, its datatype and its language tag. The key of a blank node holds the index of its source. A term with a part in
 * a large value is TERM_LONG and is keyed by its place, so each occurrence is a name of its own and the dictionary
 * finds the equal ones. */
static cn_status quad_row(struct ld_state *st, const struct exec_batch *batch, uint32_t row)
{
    val_ref ordinal = {0};
    CN_TRY(ld_cell(st, batch, 0, row, &ordinal));
    if (ordinal.tag != FMT_TAG_INTEGER)
        return ld_fail(st, CN_ERR_INTERNAL, "the reader gave a row without its ordinal");
    uint64_t seq = 0;
    CN_TRY(ld_seq(st, (uint64_t)ordinal.u.i, &seq));
    static const uint32_t columns[4] = {1, 2, 3, 6};
    uint8_t *key = st->work.ptr;
    for (uint32_t slot = 0; slot < 4; slot++) {
        val_ref value = {0};
        CN_TRY(ld_cell(st, batch, columns[slot], row, &value));
        if (value.tag == FMT_TAG_NULL && slot == 3 && st->src.rdf_graph.len != 0)
            ld_text_value(st->src.rdf_graph, FMT_TAG_IRI, &value);
        if (value.tag == FMT_TAG_NULL) continue;
        const uint8_t kind = ld_value_tag(&value);
        bool long_term = value.tag == FMT_TAG_LOB_REF && kind != FMT_TAG_BYTES;
        if (kind == FMT_TAG_STRING && !long_term) {
            val_ref part = {0};
            CN_TRY(ld_cell2(st, batch, 4, row, &part));
            long_term = part.tag == FMT_TAG_LOB_REF;
            CN_TRY(ld_cell2(st, batch, 5, row, &part));
            long_term |= part.tag == FMT_TAG_LOB_REF;
        }
        cn_slice text = {nullptr, 0};
        uint32_t len = 1;
        if (long_term) {
            key[0] = TERM_LONG;
            base_put_le64(key + 1, seq);
            key[9] = (uint8_t)slot;
            len = 10;
            CN_TRY(long_part(st, &value, key, &len));
            val_ref part = {.tag = FMT_TAG_NULL};
            if (kind == FMT_TAG_STRING) CN_TRY(ld_cell2(st, batch, 4, row, &part));
            CN_TRY(long_part(st, &part, key, &len));
            if (kind == FMT_TAG_STRING) CN_TRY(ld_cell2(st, batch, 5, row, &part));
            CN_TRY(long_part(st, &part, key, &len));
        } else if (kind == FMT_TAG_BYTES) {
            key[0] = TERM_BLANK;
            base_put_be32(key + len, st->src_index);
            len += 4;
            if (value.tag == FMT_TAG_LOB_REF) {
                CN_TRY(long_label(st, &value, key, &len));
            } else {
                CN_TRY(cell_text(st, &value, &text));
                len += put_text(key + len, text);
            }
        } else if (kind == FMT_TAG_IRI) {
            CN_TRY(cell_text(st, &value, &text));
            key[0] = TERM_IRI;
            len += put_text(key + len, text);
        } else {
            CN_TRY(cell_text(st, &value, &text));
            key[0] = TERM_LITERAL;
            base_put_be32(key + len, (uint32_t)text.len);
            len += 4;
            len += put_text(key + len, text);
            // The datatype and the language tag are read into the second cell slot, after the lexical form is copied.
            val_ref datatype = {0}, lang = {0};
            CN_TRY(ld_cell2(st, batch, 4, row, &datatype));
            CN_TRY(cell_text(st, &datatype, &text));
            base_put_be32(key + len, (uint32_t)text.len);
            len += 4;
            len += put_text(key + len, text);
            CN_TRY(ld_cell2(st, batch, 5, row, &lang));
            CN_TRY(cell_text(st, &lang, &text));
            len += put_text(key + len, text);
        }
        uint8_t place[12];
        base_put_le64(place, seq);
        base_put_le32(place + 8, slot);
        CN_TRY(ld_sort_add(st, key, len, st->label_occ++, place, sizeof place));
    }
    return CN_OK;
}

/* Reads every row of every quad source into the sorter; CN_WAIT while a reader waits. */
static cn_status quads_parse(struct ld_state *st)
{
    struct exec_batch *batch = (struct exec_batch *)st->batch.ptr;
    for (;;) {
        if (!st->source_open) {
            uint32_t index = 0;
            CN_TRY(ld_next_source(st, LD_QUADS, &index));
            if (index == st->spec.n_sources) return CN_OK;
            st->src_index = index;
            st->cur_source = index + 1;
            CN_TRY(st->spec.source(st->spec.ctx, index, &st->src));
            const cn_status opened = ld_open_input(st, &st->src);
            st->open_failed = opened != CN_OK;
            CN_TRY(opened);
            st->batch_rows = 0;
            st->batch_row = 0;
        }
        if (st->batch_row >= st->batch_rows) {
            const cn_status status = ld_source_next(st);
            if (status == CN_EOF)
                ld_source_close(st);
            else
                CN_TRY(status);
            continue;
        }
        CN_TRY(quad_row(st, batch, st->batch_row));
        st->batch_row++;
        st->rows_read++;
    }
}

/* The RDF value of a long term held at aux: its IRI, or the literal made from its parts. */
static cn_status long_value(struct ld_state *st, val_ref *out)
{
    val_ref parts[3];
    CN_TRY(long_parts(st->aux.ptr, st->ulen, parts));
    if (ld_value_tag(&parts[0]) == FMT_TAG_IRI) {
        *out = parts[0];
        return CN_OK;
    }
    st->exec->wait = &st->wait;
    return exec_literal_term(st->exec, &parts[0], &parts[1], &parts[2], out);
}

/* The RDF value of the term key held at aux. CN_WAIT while a blank node block is being taken or a datatype is being
 * interned; the same call then runs again. */
static cn_status term_value(struct ld_state *st, val_ref *out)
{
    const uint8_t *key = st->aux.ptr;
    const uint32_t len = st->ulen;
    if (len < 1) return CN_ERR_CORRUPT_TEMP;
    if (key[0] == TERM_IRI) {
        *out = (val_ref){.tag = FMT_TAG_IRI, .u.s = {key + 1, len - 1}};
        return CN_OK;
    }
    if (key[0] == TERM_LONG) return long_value(st, out);
    if (key[0] == TERM_BLANK) {
        if (st->blank_left == 0) {
            // Ids are taken one block at a time. The ids that a load leaves unused are never given out.
            const uint64_t left = st->n_names - st->uidx;
            const uint64_t n = left < BLANK_BLOCK ? left : BLANK_BLOCK;
            CN_TRY(txn_seq_take(st->exec->txn, FMT_SEQ_TERM, 0, n, &st->wait, &st->blank_next));
            st->blank_left = n;
        }
        *out = (val_ref){.tag = FMT_TAG_BLANK_NODE, .u.i = (int64_t)st->blank_next};
        st->blank_next++;
        st->blank_left--;
        return CN_OK;
    }
    if (key[0] != TERM_LITERAL || len < 9) return CN_ERR_CORRUPT_TEMP;
    const uint32_t lex_len = base_be32(key + 1);
    if (lex_len > len - 9) return CN_ERR_CORRUPT_TEMP;
    const uint8_t *dt = key + 5 + lex_len;
    const uint32_t dt_len = base_be32(dt);
    if (dt_len > len - 9 - lex_len) return CN_ERR_CORRUPT_TEMP;
    const uint32_t lang_len = len - 9 - lex_len - dt_len;
    const val_ref lexical = {.tag = FMT_TAG_STRING, .u.s = {key + 5, lex_len}};
    const val_ref datatype =
        dt_len == 0 ? (val_ref){.tag = FMT_TAG_NULL} : (val_ref){.tag = FMT_TAG_IRI, .u.s = {dt + 4, dt_len}};
    const val_ref lang = lang_len == 0 ? (val_ref){.tag = FMT_TAG_NULL}
                                       : (val_ref){.tag = FMT_TAG_STRING, .u.s = {dt + 4 + dt_len, lang_len}};
    st->exec->wait = &st->wait;
    return exec_literal_term(st->exec, &lexical, &datatype, &lang, out);
}

static bool same_lob(const val_ref *a, const val_ref *b)
{
    return a->tag == FMT_TAG_LOB_REF && b->tag == FMT_TAG_LOB_REF && memcmp(a->u.raw, b->u.raw, sizeof(lob_loc)) == 0;
}

/* The entry of a term value in TERMV: its value encoding or, for a large value, the tag and the locator of a copy that
 * the loader owns. The large parts of a long term that the value does not keep are dropped. */
static cn_status termv_put(struct ld_state *st, const val_ref *value)
{
    uint8_t *entry = st->work.ptr;
    uint32_t n = 0;
    val_ref parts[3] = {{.tag = FMT_TAG_NULL}, {.tag = FMT_TAG_NULL}, {.tag = FMT_TAG_NULL}};
    if (((const uint8_t *)st->aux.ptr)[0] == TERM_LONG) CN_TRY(long_parts(st->aux.ptr, st->ulen, parts));
    if (value->tag == FMT_TAG_LOB_REF) {
        lob_loc loc;
        memcpy(&loc, value->u.raw, sizeof loc);
        if (!same_lob(value, &parts[0])) {
            // A large result of a function: the statement's lob table counts it until the copy is made.
            CN_TRY(ld_lob_copy(st, value, &loc));
            exec_lob_unref(st->exec->lobs, (const lob_loc *)(const void *)value->u.raw);
            st->long_terms = true;
        }
        entry[0] = FMT_TAG_LOB_REF;
        memcpy(entry + 1, &loc, sizeof loc);
        n = 1 + sizeof loc;
    } else {
        CN_TRY(ld_encode_value(st, value, entry, SORT_RECORD_MAX, &n));
        if (entry[0] == FMT_TAG_LOB_REF) st->long_terms = true;
    }
    CN_TRY(ld_put_var(st, LD_S_TERMV, entry, n, st->pay.ptr, 0));
    for (uint32_t i = 0; i < 3; i++)
        if (parts[i].tag == FMT_TAG_LOB_REF && !same_lob(value, &parts[i]))
            lob_drop_temp(&st->exec->run, (const lob_loc *)(const void *)parts[i].u.raw);
    return CN_OK;
}

/* Writes the value encoding of each distinct term of NAMES (reader 1) to TERMV, in the same order. A term is held at
 * aux until its value is written, so after a wait the pass goes on with it. */
static cn_status quads_values(struct ld_state *st)
{
    for (;;) {
        if (!st->have_u) {
            uint32_t klen = 0, unused = 0;
            const cn_status status = ld_read_var(st, 1, st->aux.ptr, &klen, st->pay.ptr, &unused, SORT_RECORD_MAX, 0);
            if (status == CN_EOF) break;
            CN_TRY(status);
            st->ulen = klen;
            st->have_u = true;
        }
        val_ref value = {0};
        CN_TRY(term_value(st, &value));
        CN_TRY(termv_put(st, &value));
        st->have_u = false;
        st->uidx++;
    }
    ld_reader_close(st, 1);
    CN_TRY(ld_stream_seal(st, LD_S_TERMV));
    return CN_OK;
}

/* The term value at idx for the batch, read from TERMV. The reading restarts at idx 0, because a wait reads the entries
 * again. */
static cn_status termv_entry(void *ctx, uint64_t idx, val_ref *val)
{
    struct ld_state *st = ctx;
    if (idx == 0) CN_TRY(ld_reader_rewind(st, 0));
    uint32_t klen = 0, plen = 0;
    CN_TRY(ld_read_var(st, 0, st->work.ptr, &klen, st->pay.ptr, &plen, SORT_RECORD_MAX, 0));
    const uint8_t *entry = st->work.ptr;
    if (klen == 1 + sizeof(lob_loc) && entry[0] == FMT_TAG_LOB_REF) {
        *val = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(val->u.raw, entry + 1, sizeof(lob_loc));
        return CN_OK;
    }
    base_cursor cur = {entry, entry + klen};
    if (!val_decode(&cur, val) || cur.p != cur.end) return CN_ERR_CORRUPT_TEMP;
    return CN_OK;
}

/* Drops the loader's large values in TERMV, once the dictionary holds their terms. */
static cn_status termv_drop_lobs(struct ld_state *st)
{
    for (uint64_t i = 0; i < st->n_names; i++) {
        val_ref value;
        CN_TRY(termv_entry(st, i, &value));
        if (value.tag == FMT_TAG_LOB_REF) lob_drop_temp(&st->exec->run, (const lob_loc *)(const void *)value.u.raw);
    }
    return CN_OK;
}

static cn_status termv_id(void *ctx, uint64_t idx, uint64_t id)
{
    return ld_vec_put(&((struct ld_state *)ctx)->name_ids, idx, &id);
}

/* Puts the quads of IDS_SORTED (reader 1) through the store; each quad is the run of one sequence. A quad is held until
 * it is put, so after a wait the pass goes on with it. */
static cn_status quads_write(struct ld_state *st)
{
    for (;;) {
        if (!st->quad_held) {
            if (!st->have_ids) break;
            const uint64_t seq = st->ids_seq;
            memset(st->quad, 0, sizeof st->quad);
            while (st->have_ids && st->ids_seq == seq) {
                if (st->ids_slot >= 4) return CN_ERR_CORRUPT_TEMP;
                st->quad[st->ids_slot] = st->ids_id;
                CN_TRY(ld_ids_advance(st));
            }
            st->quad_held = true;
        }
        if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
        bool was_new = false;
        const cn_status status = store_quad_put(st->exec->txn, &st->wst, &st->wait, st->instance, st->quad, &was_new);
        st->wait_armed = status == CN_WAIT;
        CN_TRY(status);
        if (was_new)
            st->result.quads_loaded++;
        else
            st->result.duplicates_dropped++;
        st->quad_held = false;
    }
    ld_reader_close(st, 1);
    ld_stream_drop(st, LD_S_IDS_SORTED);
    return CN_OK;
}

/* Under silent, a document that cannot be opened, is not well formed or holds a term that the loader refuses loads
 * nothing and is not an error. Only failures before the first write are dropped this way. A cancel, a full temp and an
 * I/O error while reading still fail (u_sparql_silent_scope). */
static cn_status document_failed(struct ld_state *st, cn_status status)
{
    const bool document =
        (st->open_failed && status == CN_ERR_IO) ||
        (status >= CN_ERR_SYNTAX && status <= CN_ERR_FILE_ACCESS_DENIED && status != CN_ERR_CANCELLED) ||
        (status >= CN_ERR_IMPORT_CORRUPT && status <= CN_ERR_UNSUPPORTED_RDF12);
    if (!st->spec.silent || !document) return status;
    ld_source_close(st);
    for (uint32_t r = 0; r < 2; r++) ld_reader_close(st, r);
    if (st->sorter_open) ld_sort_close(st);
    st->rows_read = st->at;
    memset(st->exec->run.error, 0, sizeof *st->exec->run.error);
    return CN_OK;
}

/* The steps before the first write: reading the documents, their distinct terms, and the values of those terms. */
static cn_status quads_read(struct ld_state *st)
{
    if (st->sub == Q_OPEN) {
        CN_TRY(ld_sort_open(st, SORT_RECORD_MAX));
        st->cur_source = 0;
        st->at = st->rows_read;
        st->sub = Q_PARSE;
    }
    if (st->sub == Q_PARSE) {
        CN_TRY(quads_parse(st));
        CN_TRY(ld_names_split(st));
        CN_TRY(ld_stream_open(st, LD_S_TERMV));
        st->have_u = false;
        st->uidx = 0;
        st->blank_left = 0;
        st->sub = Q_VALUES;
    }
    CN_TRY(quads_values(st));
    CN_TRY(ld_reader_open(st, 0, LD_S_TERMV));
    st->sub = Q_INTERN;
    return CN_OK;
}

cn_status ld_pass_quads(struct ld_state *st)
{
    if (st->n_quad_sources == 0) return CN_OK;
    if (st->sub < Q_INTERN) {
        const cn_status status = quads_read(st);
        if (status != CN_OK) return document_failed(st, status);
    }
    if (st->sub == Q_INTERN) {
        if (st->n_names != 0) {
            if (!st->wait_armed) memset(&st->wst, 0, sizeof st->wst);
            const cn_status status = store_intern_each(st->exec->txn, &st->wst, &st->wait, FMT_KS_TERM2ID, 0,
                                                       st->instance, 0, st->n_names, termv_entry, termv_id, st);
            st->wait_armed = status == CN_WAIT;
            CN_TRY(status);
            if (st->long_terms) CN_TRY(termv_drop_lobs(st));
        }
        ld_reader_close(st, 0);
        ld_stream_drop(st, LD_S_TERMV);
        CN_TRY(ld_reader_open(st, 1, LD_S_NAMES));
        st->sub = Q_JOIN;
    }
    if (st->sub == Q_JOIN) {
        CN_TRY(ld_names_join(st));
        st->sub = Q_SORT;
    }
    if (st->sub == Q_SORT) {
        CN_TRY(ld_sort_stream(st, LD_S_IDS, LD_S_IDS_SORTED, 12, false));
        CN_TRY(ld_reader_open(st, 1, LD_S_IDS_SORTED));
        st->quad_held = false;
        CN_TRY(ld_ids_advance(st));
        st->sub = Q_WRITE;
    }
    return quads_write(st);
}
