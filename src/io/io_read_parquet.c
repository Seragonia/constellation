/* The Parquet reader: one row group at a time, its zstd pages decompressed first into one kept stream, then each
 * column decoded into one stream of cell records, which batches zip with a cursor per column. */
#include "io_parquet.h"

#include <string.h>

enum : uint8_t { PHASE_GROUP, PHASE_ZIP, PHASE_END };
enum : int32_t { PAGE_DATA = 0, PAGE_INDEX = 1, PAGE_DICTIONARY = 2, PAGE_DATA_V2 = 3 };

struct page_header {
    uint64_t length; /* of the header itself */
    int32_t type;
    int32_t uncompressed;
    int32_t compressed;
    int32_t crc;
    int32_t num_values;
    int32_t encoding;
    int32_t def_encoding;
    int32_t rep_encoding;
    int32_t def_len;
    int32_t rep_len;
    bool has_crc;
    bool values_compressed;
};

static cn_status corrupt(struct io_reader_state *reader, uint64_t offset, const char *reason)
{
    (void)io_source_error(reader, CN_ERR_IMPORT_CORRUPT, offset, reason);
    return CN_ERR_IMPORT_CORRUPT;
}

static cn_status sub_header(struct io_thrift_reader *thrift, int16_t which, struct page_header *out)
{
    CN_TRY(io_thrift_struct_begin(thrift));
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(thrift, &id, &type));
        if (type == IO_THRIFT_STOP) return CN_OK;
        int32_t *field = nullptr;
        if (id == 1)
            field = &out->num_values;
        else if ((which != 8 && id == 2) || (which == 8 && id == 4))
            field = &out->encoding;
        else if (which == 5 && id == 3)
            field = &out->def_encoding;
        else if (which == 5 && id == 4)
            field = &out->rep_encoding;
        else if (which == 8 && id == 5)
            field = &out->def_len;
        else if (which == 8 && id == 6)
            field = &out->rep_len;
        if (which == 8 && id == 7)
            CN_TRY(io_thrift_bool(thrift, type, &out->values_compressed));
        else if (field != nullptr)
            CN_TRY(io_thrift_i32(thrift, type, field));
        else
            CN_TRY(io_thrift_skip(thrift, type));
    }
}

static cn_status page_header(struct io_reader_state *reader, uint64_t pos, uint64_t end, struct page_header *out)
{
    *out = (struct page_header){.type = -1,
                                .uncompressed = -1,
                                .compressed = -1,
                                .num_values = -1,
                                .def_encoding = 3,
                                .rep_encoding = 3,
                                .values_compressed = true};
    struct io_thrift_reader thrift;
    pq_thrift_open(reader, &thrift, pos, end);
    CN_TRY(io_thrift_struct_begin(&thrift));
    int16_t sub = 0;
    for (;;) {
        int16_t id = 0;
        uint8_t type = 0;
        CN_TRY(io_thrift_field(&thrift, &id, &type));
        if (type == IO_THRIFT_STOP) break;
        if (id == 1) {
            CN_TRY(io_thrift_i32(&thrift, type, &out->type));
        } else if (id == 2) {
            CN_TRY(io_thrift_i32(&thrift, type, &out->uncompressed));
        } else if (id == 3) {
            CN_TRY(io_thrift_i32(&thrift, type, &out->compressed));
        } else if (id == 4) {
            CN_TRY(io_thrift_i32(&thrift, type, &out->crc));
            out->has_crc = true;
        } else if ((id == 5 || id == 7 || id == 8) && type == IO_THRIFT_STRUCT) {
            sub = id;
            CN_TRY(sub_header(&thrift, id, out));
        } else {
            CN_TRY(io_thrift_skip(&thrift, type));
        }
    }
    out->length = io_thrift_pos(&thrift) - pos;
    bool known = (out->type == PAGE_DATA && sub == 5) || (out->type == PAGE_DICTIONARY && sub == 7) ||
                 (out->type == PAGE_DATA_V2 && sub == 8) || out->type == PAGE_INDEX;
    if (!known || out->compressed < 0 || out->uncompressed < 0 || (out->type != PAGE_INDEX && out->num_values < 0) ||
        out->def_len < 0 || out->rep_len < 0 || (uint64_t)out->compressed > end - pos - out->length)
        return corrupt(reader, pos, "Parquet page header is inconsistent");
    if (out->type == PAGE_DATA_V2 && ((int64_t)out->def_len + out->rep_len > out->compressed ||
                                      (int64_t)out->def_len + out->rep_len > out->uncompressed))
        return corrupt(reader, pos, "Parquet page levels longer than the page");
    return CN_OK;
}

static cn_status check_crc(struct io_reader_state *reader, uint64_t body, uint64_t len, int32_t want)
{
    uint8_t *buf = pq_win(reader, PQ_WIN_WORK + PQ_WORK_IN);
    uint32_t crc = 0;
    for (uint64_t done = 0; done < len;) {
        uint32_t got = 0;
        uint32_t ask = len - done < PQ_IO_BYTES ? (uint32_t)(len - done) : PQ_IO_BYTES;
        CN_TRY(reader->src->read_at(reader->src->ctx, body + done, buf, ask, &got));
        if (got == 0) return corrupt(reader, body + done, "Parquet file ends inside a page");
        crc = io_crc32(crc, buf, got);
        done += got;
    }
    return crc == (uint32_t)want ? CN_OK : corrupt(reader, body, "Parquet page checksum differs");
}

/* LZ4 (codec 5) is Hadoop-framed only when its block headers cover the page exactly and give its size. */
static cn_status lz4_variant(struct io_reader_state *reader, uint64_t body, uint64_t len, uint64_t size, uint8_t *codec)
{
    uint64_t where = 0;
    uint64_t total = 0;
    *codec = IO_CODEC_LZ4_RAW;
    while (len - where >= 8) {
        uint8_t head[8];
        uint32_t got = 0;
        CN_TRY(reader->src->read_at(reader->src->ctx, body + where, head, 8, &got));
        if (got != 8) return CN_OK;
        uint64_t decoded = (uint64_t)head[0] << 24 | (uint64_t)head[1] << 16 | (uint64_t)head[2] << 8 | head[3];
        uint64_t stored = (uint64_t)head[4] << 24 | (uint64_t)head[5] << 16 | (uint64_t)head[6] << 8 | head[7];
        if (stored == 0 || stored > len - where - 8) return CN_OK;
        where += 8 + stored;
        total += decoded;
    }
    if (where == len && total == size) *codec = IO_CODEC_LZ4_HADOOP;
    return CN_OK;
}

/* Source bytes [body, body + len) through codec, its output appended to out when not null. finish: the input ends
 * there and the codec must come to its end; else more input follows (the row group's kept zstd decoder). */
static cn_status run_codec(struct io_reader_state *reader, struct io_codec *codec, uint64_t body, uint64_t len,
                           struct tmp_stream *out, bool finish)
{
    uint8_t *input = pq_win(reader, PQ_WIN_WORK + PQ_WORK_IN);
    uint8_t *dst = pq_win(reader, PQ_WIN_WORK + PQ_WORK_OUT);
    bool done = false;
    for (uint64_t fed = 0;;) {
        uint32_t have = 0;
        if (fed < len) {
            uint32_t ask = len - fed < PQ_IO_BYTES ? (uint32_t)(len - fed) : PQ_IO_BYTES;
            CN_TRY(reader->src->read_at(reader->src->ctx, body + fed, input, ask, &have));
            if (have == 0) return corrupt(reader, body + fed, "Parquet file ends inside a page");
        }
        bool last = finish && fed + have == len;
        for (uint32_t used_all = 0; !done;) {
            uint32_t used = 0;
            uint32_t made = 0;
            CN_TRY(io_codec_run(codec, (cn_slice){input + used_all, have - used_all}, last, dst, PQ_IO_BYTES, &used,
                                &made, &done));
            used_all += used;
            if (made > 0 && out != nullptr) CN_TRY(tmp_stream_append(out, (cn_slice){dst, made}));
            if (used == 0 && made == 0) {
                if (used_all == have) break;
                return corrupt(reader, body + fed, "Parquet page does not decompress");
            }
        }
        fed += have;
        if (done) return fed == len ? CN_OK : corrupt(reader, body + fed, "Parquet page continues after its data");
        if (fed == len && !finish) return CN_OK;
        if (fed == len && have == 0) return corrupt(reader, body + fed, "Parquet page ends inside its data");
    }
}

static uint64_t kept_length(const struct io_codec *codec)
{
    return io_hist_length(&((struct io_codec_state *)codec->state)->hist);
}

/* What of a page goes through the codec: its body, or a v2 page's values when compressed. */
static void codec_part(const struct page_header *header, uint64_t body, uint64_t *off, uint64_t *len, uint64_t *size)
{
    uint64_t levels = header->type == PAGE_DATA_V2 ? (uint64_t)header->def_len + (uint64_t)header->rep_len : 0;
    *off = body + levels;
    *len = (uint64_t)header->compressed - levels;
    *size = (uint64_t)header->uncompressed - levels;
}

/* Every zstd page of the row group through one kept decoder; each column's start noted in PAGED. */
static cn_status zstd_pages(struct io_reader_state *reader, uint8_t saved[TMP_SAVED_BYTES], bool *any)
{
    const struct io_read_parquet *pstate = pq_of(reader);
    struct pq_slot slot;
    *any = false;
    for (uint32_t leaf = 0; leaf < pstate->n_leaves && !*any; leaf++) {
        CN_TRY(pq_slot_get(reader, leaf, &slot));
        *any = slot.chunk.codec == IO_CODEC_ZSTD;
    }
    if (!*any) return CN_OK;
    struct io_codec *codec = (struct io_codec *)pq_win(reader, PQ_WIN_CODEC);
    CN_TRY(io_codec_open_kept(codec, &reader->ctx->run, IO_CODEC_ZSTD, UINT64_MAX));
    struct io_hist_cache cache = {.ctx = &reader->ctx->run};
    struct io_codec_state *decoder = (struct io_codec_state *)codec->state;
    ((struct io_hist_state *)decoder->hist.state)->cache = &cache;
    cn_status status = CN_OK;
    for (uint32_t leaf = 0; leaf < pstate->n_leaves && status == CN_OK; leaf++) {
        status = pq_slot_get(reader, leaf, &slot);
        const struct pq_chunk *chunk = &slot.chunk;
        if (status != CN_OK || chunk->codec != IO_CODEC_ZSTD) continue;
        slot.paged = kept_length(codec);
        status = pq_slot_put(reader, leaf, &slot);
        uint64_t end = chunk->start + chunk->length;
        for (uint64_t pos = chunk->start; pos < end && status == CN_OK;) {
            struct page_header header;
            status = page_header(reader, pos, end, &header);
            if (status != CN_OK) break;
            uint64_t body = pos + header.length;
            pos = body + (uint64_t)header.compressed;
            if (header.type == PAGE_INDEX || (header.type == PAGE_DATA_V2 && !header.values_compressed)) continue;
            uint64_t off = 0;
            uint64_t len = 0;
            uint64_t size = 0;
            codec_part(&header, body, &off, &len, &size);
            uint64_t before = kept_length(codec);
            status = run_codec(reader, codec, off, len, nullptr, false);
            if (status == CN_OK && kept_length(codec) - before != size)
                status = corrupt(reader, body, "Parquet page size differs from its header");
        }
    }
    if (status == CN_OK) status = run_codec(reader, codec, 0, 0, nullptr, true);
    struct tmp_stream kept;
    if (status == CN_OK) status = io_codec_kept(codec, &kept);
    io_codec_close(codec);
    CN_TRY(status);
    tmp_stream_save(&kept, saved);
    return CN_OK;
}

struct chunk_walk {
    struct tmp_stream paged; /* the row group's zstd pages, loaded for a zstd column */
    struct tmp_stream page;  /* one page of another codec, decompressed */
    struct tmp_stream dict;
    uint64_t dict_n;
    uint64_t dict_stride;
    uint64_t paged_pos;
};

/* The page's values (and a v2 page's levels) located; another codec's page decompressed into walk->page. */
static cn_status locate(struct io_reader_state *reader, const struct pq_chunk *chunk, const struct page_header *header,
                        uint64_t pos, struct chunk_walk *walk, struct pq_page *page)
{
    uint64_t body = pos + header->length;
    uint64_t off = 0;
    uint64_t len = 0;
    uint64_t size = 0;
    codec_part(header, body, &off, &len, &size);
    bool page_v2 = header->type == PAGE_DATA_V2;
    *page = (struct pq_page){.levels = {.src = reader->src},
                             .rep_off = body,
                             .rep_len = (uint64_t)header->rep_len,
                             .levels_off = body + (uint64_t)header->rep_len,
                             .def_len = (uint64_t)header->def_len,
                             .offset = pos,
                             .num_values = (uint32_t)header->num_values,
                             .encoding = (uint32_t)header->encoding,
                             .def_encoding = (uint32_t)header->def_encoding,
                             .rep_encoding = (uint32_t)header->rep_encoding,
                             .v2 = page_v2,
                             .dictionary = header->type == PAGE_DICTIONARY};
    if (chunk->codec == IO_CODEC_NONE || (page_v2 && !header->values_compressed)) {
        if (len != size) return corrupt(reader, pos, "Parquet uncompressed page sizes differ");
        page->values = (struct pq_bytes){.src = reader->src};
        page->values_off = off;
        page->values_end = off + len;
        return CN_OK;
    }
    if (chunk->codec == IO_CODEC_ZSTD) {
        page->values = (struct pq_bytes){.stream = &walk->paged};
        page->values_off = walk->paged_pos;
        page->values_end = walk->paged_pos + size;
        walk->paged_pos += size;
        return CN_OK;
    }
    uint8_t codec_id = chunk->codec;
    if (codec_id == IO_CODEC_LZ4_HADOOP) CN_TRY(lz4_variant(reader, off, len, size, &codec_id));
    tmp_stream_drop(&walk->page);
    CN_TRY(tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, &walk->page));
    struct io_codec *codec = (struct io_codec *)pq_win(reader, PQ_WIN_CODEC);
    CN_TRY(io_codec_open(codec, &reader->ctx->run, codec_id, true, size));
    cn_status status = run_codec(reader, codec, off, len, &walk->page, true);
    io_codec_close(codec);
    CN_TRY(status);
    CN_TRY(tmp_stream_seal(&walk->page));
    page->values = (struct pq_bytes){.stream = &walk->page};
    page->values_off = 0;
    page->values_end = size;
    return CN_OK;
}

static cn_status dictionary(struct io_reader_state *reader, const struct pq_leaf *leaf, const struct pq_page *page,
                            struct chunk_walk *walk)
{
    if (walk->dict_n > 0 || walk->dict.length > 0)
        return corrupt(reader, page->offset, "Parquet column chunk with two dictionaries");
    CN_TRY(tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, &walk->dict));
    struct pq_sink sink = {.stream = &walk->dict, .count_only = true};
    CN_TRY(pq_decode_page(reader, leaf, page, nullptr, &sink));
    walk->dict_stride = sink.stride;
    sink = (struct pq_sink){.stream = &walk->dict};
    CN_TRY(pq_decode_page(reader, leaf, page, nullptr, &sink));
    walk->dict_n = page->num_values;
    return tmp_stream_seal(&walk->dict);
}

static cn_status decode_column(struct io_reader_state *reader, const struct pq_slot *slot, struct chunk_walk *walk)
{
    const struct pq_chunk *chunk = &slot->chunk;
    const struct pq_leaf *leaf = &slot->leaf;
    struct io_read_parquet *pstate = pq_of(reader);
    uint64_t end = chunk->start + chunk->length;
    uint64_t values = 0;
    walk->paged_pos = slot->paged;
    for (uint64_t pos = chunk->start; pos < end;) {
        struct page_header header;
        CN_TRY(page_header(reader, pos, end, &header));
        uint64_t body = pos + header.length;
        if (header.has_crc) CN_TRY(check_crc(reader, body, (uint64_t)header.compressed, header.crc));
        if (header.type != PAGE_INDEX) {
            struct pq_page page;
            CN_TRY(locate(reader, chunk, &header, pos, walk, &page));
            if (page.dictionary) {
                CN_TRY(dictionary(reader, leaf, &page, walk));
            } else {
                if (values + page.num_values > chunk->num_values)
                    return corrupt(reader, pos, "Parquet pages hold more values than their column chunk");
                struct pq_dict dict = {.stream = walk->dict_n > 0 ? &walk->dict : nullptr,
                                       .n = walk->dict_n,
                                       .stride = walk->dict_stride};
                struct pq_sink sink = {.stream = &pstate->cells.live, .length = pstate->cells.live.length};
                CN_TRY(pq_decode_page(reader, leaf, &page, &dict, &sink));
                values += page.num_values;
            }
        }
        pos = body + (uint64_t)header.compressed;
    }
    if (values != chunk->num_values)
        return corrupt(reader, chunk->start, "Parquet pages hold fewer values than their column chunk");
    return CN_OK;
}

static cn_status decode_group(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    struct tmp_stream *cells = &pstate->cells.live;
    CN_TRY(pq_group_load(reader, pstate->group, &pstate->group_rows));
    uint8_t zstd_saved[TMP_SAVED_BYTES] = {0};
    bool any_zstd = false;
    CN_TRY(zstd_pages(reader, zstd_saved, &any_zstd));
    struct chunk_walk walk = {0};
    cn_status status = tmp_stream_create(&reader->ctx->run, TMP_REWINDABLE, cells);
    for (uint32_t leaf = 0; leaf < pstate->n_leaves && status == CN_OK; leaf++) {
        struct pq_slot slot;
        status = pq_slot_get(reader, leaf, &slot);
        if (status != CN_OK) break;
        slot.cursor = cells->length;
        status = pq_slot_put(reader, leaf, &slot);
        bool zstd = slot.chunk.codec == IO_CODEC_ZSTD;
        if (zstd && status == CN_OK) status = tmp_stream_load(&reader->ctx->run, zstd_saved, &walk.paged);
        if (status == CN_OK) status = decode_column(reader, &slot, &walk);
        // Each stream is open only while its column is read.
        if (zstd && walk.paged.length > 0) tmp_stream_save(&walk.paged, zstd_saved);
        tmp_stream_drop(&walk.page);
        tmp_stream_drop(&walk.dict);
        walk = (struct chunk_walk){0};
    }
    if (status == CN_OK) status = tmp_stream_seal(cells);
    if (any_zstd) io_drop_saved(&reader->ctx->run, zstd_saved);
    if (status == CN_OK && pstate->has_nested) status = pq_nested_sort(reader);
    if (status != CN_OK) {
        tmp_stream_drop(cells);
        tmp_stream_drop(&pstate->nested.live);
    }
    return status;
}

/* A large cell's content from the cells stream, through the scratch area. */
struct cell_source {
    struct io_reader_state *reader;
    uint64_t off;
    uint64_t len;
};

static cn_status cell_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    struct cell_source *source = ctx;
    struct io_reader_state *reader = source->reader;
    uint8_t *scratch = pq_win(reader, PQ_WIN_WORK + PQ_WORK_SCRATCH);
    for (uint64_t done = 0; done < source->len;) {
        uint32_t got = 0;
        uint32_t want = source->len - done < PQ_WORK_NAME ? (uint32_t)(source->len - done) : PQ_WORK_NAME;
        CN_TRY(tmp_stream_read_at(&pq_of(reader)->cells.live, source->off + done, scratch, want, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(piece(piece_ctx, (cn_slice){scratch, got}));
        done += got;
    }
    return CN_OK;
}

enum : uint32_t { AHEAD_HEAD = 16 }; /* a share starts with the offset u64 and length u32 of the bytes it holds */

/* The zip takes one cell of each leaf in turn, from places far apart in the cells stream, which the stream's one
 * window would load again from disk for nearly every cell: each leaf reads ahead into its own share of one slab. */
static cn_status ahead_open(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    struct run_ctx *run = &reader->ctx->run;
    uint32_t share = pstate->n_leaves < 2 ? 0 : MEM_SLAB_BYTES / pstate->n_leaves / 8 * 8;
    if (share >= AHEAD_HEAD + 32) {
        CN_TRY(mem_slab_get(run->runtime, run->account, &pstate->ahead));
        memset(pstate->ahead.ptr, 0, MEM_SLAB_BYTES);
        pstate->ahead_share = share;
    }
    pstate->ahead_open = true;
    return CN_OK;
}

static void ahead_close(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    struct run_ctx *run = &reader->ctx->run;
    if (pstate->ahead.ptr != nullptr) mem_slab_put(run->runtime, run->account, pstate->ahead);
    pstate->ahead = (mem_slab){0};
    pstate->ahead_share = 0;
    pstate->ahead_open = false;
}

/* min(cap, bytes left) of the cells stream from where, through the leaf's share when they fit in it. */
static cn_status cells_read(struct io_reader_state *reader, uint32_t leaf, uint64_t where, uint8_t *dst, uint32_t cap,
                            uint32_t *got)
{
    struct io_read_parquet *pstate = pq_of(reader);
    struct tmp_stream *cells = &pstate->cells.live;
    if (!pstate->ahead_open) CN_TRY(ahead_open(reader));
    uint32_t want = cells->length - where < cap ? (uint32_t)(cells->length - where) : cap;
    if (pstate->ahead_share == 0 || want > pstate->ahead_share - AHEAD_HEAD)
        return tmp_stream_read_at(cells, where, dst, cap, got);
    uint8_t *share = (uint8_t *)pstate->ahead.ptr + leaf * pstate->ahead_share;
    uint64_t off = 0;
    uint32_t len = 0;
    memcpy(&off, share, sizeof off);
    memcpy(&len, share + 8, sizeof len);
    if (where < off || where + want > off + len) {
        CN_TRY(tmp_stream_read_at(cells, where, share + AHEAD_HEAD, pstate->ahead_share - AHEAD_HEAD, &len));
        off = where;
        memcpy(share, &off, sizeof off);
        memcpy(share + 8, &len, sizeof len);
    }
    memcpy(dst, share + AHEAD_HEAD + (where - off), want);
    *got = want;
    return CN_OK;
}

/* The leaf's next cell record: its body's place in the cells stream and its head, with an inline body, in the scratch
 * area. */
static cn_status cell_head(struct io_reader_state *reader, uint32_t leaf, struct pq_slot *slot, uint32_t *got,
                           uint64_t *body, uint32_t *len)
{
    uint8_t *scratch = pq_win(reader, PQ_WIN_WORK + PQ_WORK_SCRATCH);
    uint64_t where = slot->cursor;
    CN_TRY(cells_read(reader, leaf, where, scratch, PQ_RECORD_HEAD, got));
    if (*got < PQ_RECORD_HEAD) return CN_ERR_CORRUPT_TEMP;
    *len = (uint32_t)scratch[1] | (uint32_t)scratch[2] << 8 | (uint32_t)scratch[3] << 16 | (uint32_t)scratch[4] << 24;
    *body = where + PQ_RECORD_HEAD;
    if (*len <= FMT_INLINE_VALUE_MAX) {
        uint32_t more = 0;
        CN_TRY(cells_read(reader, leaf, *body, scratch + PQ_RECORD_HEAD, *len, &more));
        *got += more;
    }
    slot->cursor = *body + *len;
    return CN_OK;
}

/* A VARIANT's two leaves from first into column col: null when the group is. */
static cn_status zip_variant(struct io_reader_state *reader, struct exec_batch *out, uint32_t first, uint32_t col)
{
    const struct io_read_parquet *pstate = pq_of(reader);
    const uint8_t *scratch = pq_win(reader, PQ_WIN_WORK + PQ_WORK_SCRATCH);
    uint32_t got = 0;
    uint32_t lens[2];
    uint64_t bodies[2];
    uint8_t tags[2];
    struct pq_slot slots[2];
    for (uint32_t k = 0; k < 2; k++) {
        CN_TRY(pq_slot_get(reader, first + k, &slots[k]));
        slots[k].undo = slots[k].cursor;
        CN_TRY(cell_head(reader, first + k, &slots[k], &got, &bodies[k], &lens[k]));
        tags[k] = scratch[0];
        CN_TRY(pq_slot_put(reader, first + k, &slots[k]));
    }
    if (tags[0] == FMT_TAG_NULL || tags[1] == FMT_TAG_NULL) {
        if (tags[0] != tags[1])
            return io_row_error(reader, CN_ERR_IMPORT_CORRUPT, pstate->record + pstate->row + 1, col, 0,
                                "Parquet VARIANT metadata and value disagree on null", (cn_slice){nullptr, 0});
        val_ref null = {.tag = FMT_TAG_NULL};
        return exec_batch_cell_set(reader->ctx, out, col, &null);
    }
    const struct pq_leaf *leaf = &slots[0].leaf;
    uint32_t meta = leaf->variant == PQ_V_META_FIRST ? 0 : 1;
    struct pq_variant cell = {.meta = bodies[meta],
                              .meta_len = lens[meta],
                              .value = bodies[1 - meta],
                              .value_len = lens[1 - meta],
                              .row = pstate->record + pstate->row + 1,
                              .col = col,
                              .raw = leaf->raw};
    return pq_variant_set(reader, out, &cell);
}

/* The leaf's next cell into column col of out. */
cn_status pq_cell_ref(uint8_t tag, const uint8_t *body, uint32_t len, val_ref *value)
{
    *value = (val_ref){.tag = tag};
    if (tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT) {
        uint64_t bits = 0;
        for (uint32_t i = 0; i < 8; i++) bits |= (uint64_t)body[i] << (8 * i);
        if (tag == FMT_TAG_INTEGER)
            value->u.i = (int64_t)bits;
        else
            memcpy(&value->u.f, &bits, sizeof(bits));
    } else if (tag == FMT_TAG_STRING || tag == FMT_TAG_BYTES || tag == FMT_TAG_DECIMAL) {
        value->u.s = (cn_slice){body, len};
    } else if (len > 0) {
        if (len > sizeof(value->u.raw)) return CN_ERR_CORRUPT_TEMP;
        memcpy(value->u.raw, body, len);
    }
    return CN_OK;
}

static cn_status zip_cell(struct io_reader_state *reader, struct exec_batch *out, uint32_t leaf, uint32_t col)
{
    const uint8_t *scratch = pq_win(reader, PQ_WIN_WORK + PQ_WORK_SCRATCH);
    uint32_t got = 0;
    uint64_t where = 0;
    uint32_t len = 0;
    struct pq_slot slot;
    CN_TRY(pq_slot_get(reader, leaf, &slot));
    slot.undo = slot.cursor;
    CN_TRY(cell_head(reader, leaf, &slot, &got, &where, &len));
    CN_TRY(pq_slot_put(reader, leaf, &slot));
    uint8_t tag = scratch[0];
    if (len > FMT_INLINE_VALUE_MAX) {
        struct cell_source source = {reader, where, len};
        return io_set_long(reader, out, col, tag, cell_pieces, &source);
    }
    if (got < PQ_RECORD_HEAD + len) return CN_ERR_CORRUPT_TEMP;
    val_ref value;
    CN_TRY(pq_cell_ref(tag, scratch + PQ_RECORD_HEAD, len, &value));
    return exec_batch_cell_set(reader->ctx, out, col, &value);
}

/* One row's columns into out. */
static cn_status zip_row(struct io_reader_state *reader, struct exec_batch *out)
{
    const struct io_read_parquet *pstate = pq_of(reader);
    struct pq_slot slot;
    for (uint32_t leaf = 0, col = 1; leaf < pstate->n_leaves; leaf += slot.leaf.span, col++) {
        CN_TRY(pq_slot_get(reader, leaf, &slot));
        if (slot.leaf.nested)
            CN_TRY(pq_nested_set(reader, out, slot.leaf.top, col, slot.leaf.raw));
        else if (slot.leaf.variant != PQ_V_NONE)
            CN_TRY(zip_variant(reader, out, leaf, col));
        else
            CN_TRY(zip_cell(reader, out, leaf, col));
    }
    return CN_OK;
}

/* A row that did not fit: every cursor back where the row began, for the next batch. */
static cn_status unzip_row(struct io_reader_state *reader, uint64_t nested_pos)
{
    struct io_read_parquet *pstate = pq_of(reader);
    pstate->nested_pos = nested_pos;
    struct pq_slot slot;
    for (uint32_t leaf = 0; leaf < pstate->n_leaves; leaf++) {
        CN_TRY(pq_slot_get(reader, leaf, &slot));
        if (slot.leaf.nested) continue;
        slot.cursor = slot.undo;
        CN_TRY(pq_slot_put(reader, leaf, &slot));
    }
    return CN_OK;
}

static cn_status zip(struct io_reader_state *reader, struct exec_batch *out)
{
    struct io_read_parquet *pstate = pq_of(reader);
    while (pstate->row < pstate->group_rows) {
        uint64_t nested_pos = pstate->nested_pos;
        cn_status status = exec_batch_row_begin(out);
        if (status == CN_PENDING) return CN_PENDING;
        CN_TRY(status);
        // Rows count from 1: the loader's sequence 0 is a node the graph already holds.
        val_ref sequence = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(pstate->record + pstate->row + 1)};
        CN_TRY(exec_batch_cell_set(reader->ctx, out, 0, &sequence));
        CN_TRY(zip_row(reader, out));
        status = exec_batch_row_end(reader->ctx, out);
        if (status == CN_PENDING) {
            CN_TRY(unzip_row(reader, nested_pos));
            if (out->rows == 0)
                return io_source_error(reader, CN_ERR_IMPORT_LIMIT, 0, "Parquet row larger than a batch");
            return CN_PENDING;
        }
        CN_TRY(status);
        pstate->row++;
        reader->counts.rows_read++;
        reader->counts.rows_emitted++;
    }
    if (pstate->has_nested && pstate->nested_pos != pstate->nested.live.length)
        return corrupt(reader, 0, "Parquet nested leaves hold more values than their rows");
    ahead_close(reader);
    tmp_stream_drop(&pstate->cells.live);
    tmp_stream_drop(&pstate->nested.live);
    pstate->nested_pos = 0;
    pstate->record += pstate->group_rows;
    pstate->group++;
    pstate->row = 0;
    pstate->phase = PHASE_GROUP;
    return CN_OK;
}

cn_status io_parquet_open(struct io_reader_state *reader)
{
    if (reader->range.begin != 0 || reader->range.end != UINT64_MAX)
        return base_error_set(reader->ctx->run.error, CN_ERR_ARGUMENT, 0, "a Parquet source is read whole");
    if (reader->src->read_at == nullptr || reader->src->size == nullptr)
        return base_error_set(reader->ctx->run.error, CN_ERR_ARGUMENT, 0, "a Parquet source must be seekable");
    struct io_read_parquet *pstate = pq_of(reader);
    *pstate = (struct io_read_parquet){.phase = PHASE_GROUP};
    CN_TRY(pc_array_open(&pstate->table, &reader->ctx->run, sizeof(union pq_entry), 0));
    pstate->table_open = true;
    CN_TRY(pq_footer(reader));
    struct pq_slot slot;
    for (uint32_t leaf = 0; leaf < pstate->n_leaves; leaf += slot.leaf.span) {
        CN_TRY(pq_slot_get(reader, leaf, &slot));
        if (slot.leaf.name_len > PQ_NAME_BYTES)
            return io_source_error(reader, CN_ERR_IMPORT_LIMIT, slot.leaf.name_off,
                                   "Parquet column name above 1,024 bytes");
    }
    return CN_OK;
}

cn_status io_parquet_next(struct io_reader_state *reader, struct exec_batch *out)
{
    struct io_read_parquet *pstate = pq_of(reader);
    if (pstate->phase == PHASE_GROUP) {
        while (pstate->group < pstate->n_groups) {
            CN_TRY(pq_group_load(reader, pstate->group, &pstate->group_rows));
            if (pstate->group_rows > 0) break;
            pstate->group++;
        }
        if (pstate->group == pstate->n_groups) {
            pstate->phase = PHASE_END;
            return CN_EOF;
        }
        CN_TRY(decode_group(reader));
        pstate->phase = PHASE_ZIP;
    }
    if (pstate->phase == PHASE_END) return CN_EOF;
    struct exec_col_def *defs = (struct exec_col_def *)pq_win(reader, PQ_WIN_DEFS);
    uint32_t n_defs = pstate->n_cols + 1 > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : pstate->n_cols + 1;
    defs[0] = (struct exec_col_def){.kind = EXEC_COL_FIXED8, .flags = FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT};
    for (uint32_t i = 1; i < n_defs; i++) defs[i] = (struct exec_col_def){.kind = EXEC_COL_CELL, .group = (uint16_t)i};
    CN_TRY(exec_batch_init(out, defs, pstate->n_cols + 1, pstate->record + pstate->row, reader->batch_no));
    cn_status status = zip(reader, out);
    if (status != CN_PENDING) CN_TRY(status);
    reader->batch_no++;
    return CN_OK;
}

static cn_status parquet_column(void *ctx, uint64_t index, struct io_column *out)
{
    struct io_reader_state *reader = ctx;
    const struct io_read_parquet *pstate = pq_of(reader);
    if (index >= pstate->n_cols) return CN_ERR_ARGUMENT;
    struct pq_slot slot;
    CN_TRY(pq_slot_get(reader, 0, &slot));
    for (uint32_t leaf = 0, col = 0; col < index; col++) {
        leaf += slot.leaf.span;
        CN_TRY(pq_slot_get(reader, leaf, &slot));
    }
    const struct pq_leaf *leaf = &slot.leaf;
    uint8_t *name = pq_win(reader, PQ_WIN_WORK + PQ_WORK_NAME);
    for (uint32_t done = 0, got = 0; done < leaf->name_len; done += got) {
        CN_TRY(reader->src->read_at(reader->src->ctx, leaf->name_off + done, name + done, leaf->name_len - done, &got));
        if (got == 0) return corrupt(reader, leaf->name_off, "Parquet file ends inside a column name");
    }
    // A VARIANT holds any type: null stands for "varies".
    uint8_t tag = leaf->variant == PQ_V_NONE ? leaf->tag : leaf->raw ? FMT_TAG_LIST : FMT_TAG_NULL;
    *out =
        (struct io_column){.name = {name, leaf->name_len}, .tag = tag, .flags = leaf->nullable ? 0 : IO_COL_NOT_NULL};
    return CN_OK;
}

cn_status io_parquet_schema(struct io_reader_state *reader, struct io_schema *out)
{
    *out = (struct io_schema){.n_columns = pq_of(reader)->n_cols, .column = parquet_column, .ctx = reader};
    return CN_OK;
}

static void stream_drop(struct io_reader_state *reader, union pq_stream *stream)
{
    if (pq_of(reader)->parked)
        io_drop_saved(&reader->ctx->run, stream->saved);
    else
        tmp_stream_drop(&stream->live);
}

void io_parquet_close(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    ahead_close(reader);
    stream_drop(reader, &pstate->cells);
    stream_drop(reader, &pstate->nested);
    io_drop_saved(&reader->ctx->run, pstate->meta_saved);
    if (pstate->table_open) pc_array_close(&pstate->table);
    pstate->table_open = false;
}

/* A sealed stream to its saved bytes, in place; a closed one stays zero. */
static void stream_save(union pq_stream *stream)
{
    uint8_t saved[TMP_SAVED_BYTES] = {0};
    if (stream->live.sealed) tmp_stream_save(&stream->live, saved);
    memset(stream, 0, sizeof(*stream));
    memcpy(stream->saved, saved, sizeof(saved));
}

static cn_status stream_load(struct io_reader_state *reader, union pq_stream *stream)
{
    uint8_t saved[TMP_SAVED_BYTES];
    memcpy(saved, stream->saved, sizeof(saved));
    memset(stream, 0, sizeof(*stream));
    static const uint8_t none[TMP_SAVED_BYTES] = {0};
    if (memcmp(saved, none, sizeof(saved)) == 0) return CN_OK;
    cn_status status = tmp_stream_load(&reader->ctx->run, saved, &stream->live);
    if (status != CN_OK) {
        memcpy(stream->saved, saved, sizeof(saved));
        return status;
    }
    return CN_OK;
}

/* Between batches only the zip is in flight: its streams go to their saved bytes; the table is paged already. */
cn_status io_parquet_park(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    if (pstate->parked) return CN_OK;
    CN_TRY(pc_array_park(&pstate->table));
    ahead_close(reader);
    stream_save(&pstate->cells);
    stream_save(&pstate->nested);
    pstate->parked = true;
    return CN_OK;
}

cn_status io_parquet_unpark(struct io_reader_state *reader)
{
    struct io_read_parquet *pstate = pq_of(reader);
    if (!pstate->parked) return CN_OK;
    CN_TRY(stream_load(reader, &pstate->cells));
    cn_status status = stream_load(reader, &pstate->nested);
    if (status != CN_OK) {
        stream_save(&pstate->cells);
        return status;
    }
    pstate->parked = false;
    return CN_OK;
}
