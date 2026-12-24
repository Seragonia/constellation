/* A prepared text keeps its first piece for EXPLAIN and PROFILE. Its tail can outlive the builder. */
#include <string.h>

#include "api_builder.h"

static cn_status builder_alloc(struct api_engine *engine, mem_account account, mem_chunk *chunk, uint32_t size,
                               void **out)
{
    cn_status status = mem_chunk_alloc(chunk, size, 8, out);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(engine->mem, account, 1))
        status = mem_chunk_alloc(chunk, size, 8, out);
    return status;
}

cn_status api_builder_new(struct api_runtime *runtime, struct api_engine *engine, uint32_t kind,
                          struct api_builder **out, struct base_error *error)
{
    *out = nullptr;
    mem_account account = 0;
    mem_chunk chunk = {0};
    void *object = nullptr;
    // Takes one slab at the open. A second one taken ahead would be the one the minimum limit keeps for the statement.
    cn_status status = api_account_open(runtime, engine->busy_timeout_ms, nullptr, 1, 1, &account);
    if (status == CN_OK) status = mem_chunk_init(runtime->mem, account, &chunk);
    if (status == CN_OK) status = builder_alloc(engine, account, &chunk, sizeof(struct api_builder), &object);
    if (status == CN_OK) {
        struct api_builder *b = object;
        *b = (struct api_builder){.engine = engine, .account = account, .chunk = chunk, .kind = kind};
        *out = b;
        return CN_OK;
    }
    if (account != 0) {
        mem_chunk_deinit(&chunk);
        mem_account_close(runtime->mem, account);
    }
    return base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                          "no memory for the builder");
}

struct text_append {
    struct tmp_stream *stream;
    cn_slice bytes;
};

static enum sch_turn_result append_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    struct text_append *job = state;
    *status = tmp_stream_append(job->stream, job->bytes);
    return SCH_DONE;
}

static enum sch_turn_result drop_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    tmp_stream_drop(state);
    *status = CN_OK;
    return SCH_DONE;
}

void api_text_drop(struct api_engine *engine, struct tmp_stream *tail)
{
    if (!tail->ctx.temp) return;
    cn_status status;
    do status = api_task_run(engine->sch, drop_turn, tail);
    while (status == CN_ERR_BUSY);
    CN_ASSERT(status == CN_OK);
}

cn_status api_builder_append(struct api_builder *b, struct api_pieces *list, const uint8_t *bytes, uint64_t len,
                             struct base_error *error)
{
    for (uint64_t at = 0; at < len;) {
        uint32_t n = len - at < API_TEXT_PIECE ? (uint32_t)(len - at) : API_TEXT_PIECE;
        if (b->kind == API_BUILDER_PREPARE) {
            if (list->len == API_TEXT_PIECE) {
                struct tmp_stream *stream = &b->tail;
                if (!stream->ctx.temp) {
                    static const _Atomic uint32_t never;
                    struct run_ctx run = {.runtime = b->engine->mem,
                                          .account = b->account,
                                          .temp = b->engine->temp,
                                          .pool = b->engine->pool,
                                          .cancel = &never};
                    CN_TRY(tmp_stream_create(&run, TMP_REWINDABLE, stream));
                }
                struct text_append job = {stream, {bytes + at, len - at}};
                stream->ctx.error = error;
                cn_status status;
                do status = api_task_run(b->engine->sch, append_turn, &job);
                while (status == CN_ERR_NO_GRANT && mem_grant_grow(b->engine->mem, b->account, 1));
                stream->ctx.error = nullptr;
                b->failed = status != CN_OK;
                if (status == CN_ERR_NO_GRANT) return base_error_set(error, CN_ERR_MEMORY_LIMIT, 0, "no text buffer");
                return status;
            }
            if (n > API_TEXT_PIECE - list->len) n = (uint32_t)(API_TEXT_PIECE - list->len);
        }
        void *object = nullptr;
        cn_status status =
            builder_alloc(b->engine, b->account, &b->chunk, (uint32_t)sizeof(struct api_piece) + n, &object);
        if (status != CN_OK) {
            b->failed = true;
            return base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                                  "no memory for the text");
        }
        struct api_piece *piece = object;
        *piece = (struct api_piece){.len = n};
        memcpy(piece + 1, bytes + at, n);
        if (list->last == nullptr)
            list->first = piece;
        else
            list->last->next = piece;
        list->last = piece;
        list->len += n;
        at += n;
    }
    return CN_OK;
}

cn_status api_pieces_add(mem_runtime *runtime, mem_chunk *chunk, struct api_pieces *list, uint32_t n, uint8_t **room)
{
    void *object = nullptr;
    const uint32_t size = (uint32_t)sizeof(struct api_piece) + n;
    cn_status status = mem_chunk_alloc(chunk, size, 8, &object);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(runtime, chunk->account, 1))
        status = mem_chunk_alloc(chunk, size, 8, &object);
    if (status == CN_ERR_NO_GRANT) status = CN_ERR_MEMORY_LIMIT;
    CN_TRY(status);
    struct api_piece *piece = object;
    *piece = (struct api_piece){.len = n};
    if (list->last == nullptr)
        list->first = piece;
    else
        list->last->next = piece;
    list->last = piece;
    list->len += n;
    *room = (uint8_t *)(piece + 1);
    return CN_OK;
}

bool api_pieces_equal(const struct api_pieces *list, const uint8_t *bytes, uint64_t len)
{
    if (list->len != len) return false;
    for (const struct api_piece *piece = list->first; piece != nullptr; piece = piece->next) {
        if (memcmp(piece + 1, bytes, piece->len) != 0) return false;
        bytes += piece->len;
    }
    return true;
}

uint32_t api_pieces_copy(const struct api_pieces *list, uint64_t offset, uint8_t *dst, uint32_t cap)
{
    uint32_t done = 0;
    uint64_t start = 0;
    for (const struct api_piece *piece = list->first; piece != nullptr && done < cap; piece = piece->next) {
        if (offset + done < start + piece->len) {
            const uint64_t at = offset + done - start,
                           take = piece->len - at < cap - done ? piece->len - at : cap - done;
            memcpy(dst + done, (const uint8_t *)(piece + 1) + at, (size_t)take);
            done += (uint32_t)take;
        }
        start += piece->len;
    }
    return done;
}

void api_pieces_cursor_init(struct api_pieces_cursor *cur, const struct api_pieces *list)
{
    *cur = (struct api_pieces_cursor){.first = list->first, .piece = list->first, .start = 0};
}

cn_status api_pieces_fill(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n)
{
    struct api_pieces_cursor *cur = ctx;
    if (offset < cur->start) {
        cur->piece = cur->first;
        cur->start = 0;
    }
    while (n > 0) {
        while (cur->piece != nullptr && offset >= cur->start + cur->piece->len) {
            cur->start += cur->piece->len;
            cur->piece = cur->piece->next;
        }
        if (cur->piece == nullptr) return CN_ERR_INTERNAL;
        uint64_t take = cur->start + cur->piece->len - offset;
        if (take > n) take = n;
        memcpy(dst, (const uint8_t *)(cur->piece + 1) + (offset - cur->start), (size_t)take);
        dst += take;
        offset += take;
        n -= (uint32_t)take;
    }
    return CN_OK;
}

void api_builder_destroy(struct api_runtime *runtime, void *object)
{
    struct api_builder *b = object;
    api_text_drop(b->engine, &b->tail);
    mem_account account = b->account;
    mem_chunk chunk = b->chunk;
    mem_chunk_deinit(&chunk);
    mem_account_close(runtime->mem, account);
}
