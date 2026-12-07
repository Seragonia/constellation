/* The pieces of a statement or template under construction: each append copies its bytes into pieces of the builder's
 * chunk, and the list is read back in order. The builder holds no temp space, so an unended builder costs its chunk
 * only, given back with its handle. */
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
    // One slab at the open: a second taken ahead would be the one the minimum limit keeps for the statement.
    cn_status status = api_account_open(runtime, 1, 1, &account);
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

cn_status api_builder_append(struct api_builder *b, struct api_pieces *list, const uint8_t *bytes, uint64_t len,
                             struct base_error *error)
{
    for (uint64_t at = 0; at < len;) {
        uint32_t n = len - at < API_TEXT_PIECE ? (uint32_t)(len - at) : API_TEXT_PIECE;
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
            const uint64_t at = offset + done - start, take = piece->len - at < cap - done ? piece->len - at : cap - done;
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
    mem_account account = b->account;
    mem_chunk chunk = b->chunk;
    mem_chunk_deinit(&chunk);
    mem_account_close(runtime->mem, account);
}
