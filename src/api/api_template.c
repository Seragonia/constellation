/* Statement templates: read-only statements a host registers per open database and prepares by name. The name and
 * the text of a template live in one temp stream, kept as its saved bytes; the records sit in buckets of pages keyed by
 * the SipHash of the name, and a lookup compares the full name. */
#include "api_stmt.h"

enum : uint64_t { TMPL_BUCKETS = (uint64_t)API_TMPL_PAGES * API_TMPL_PAGE_BUCKETS };
enum : uint32_t { TMPL_CHUNK = 1024 };

static const uint8_t tmpl_key[16] = {'c', 'n', '-', 't', 'e', 'm', 'p', 'l', 'a', 't', 'e', '-', 'k', 'e', 'y', '1'};

struct api_tmpl {
    struct api_tmpl *next;
    uint8_t saved[TMP_SAVED_BYTES];
    uint64_t hash;
    uint64_t name_len;
    uint64_t text_len;
    uint32_t lang;
};

enum tmpl_op : uint8_t {
    TMPL_FIND,
    TMPL_STORE,
    TMPL_LOAD,
    TMPL_READ,
    TMPL_SAVE,
    TMPL_DISCARD,
    TMPL_CLOSE,
    TMPL_STORE_PIECES
};

/* A piece of a template's text added by cn_template_add_append: its bytes follow the header in the builder's chunk. */
struct api_tmpl_piece {
    struct api_tmpl_piece *next;
    uint32_t len;
};

struct tmpl_job {
    enum tmpl_op op;
    struct api_engine *engine;
    struct base_error *error;
    const uint8_t *name;
    uint64_t name_len;
    uint64_t hash;
    struct api_tmpl *head;
    struct api_tmpl *found;
    cn_slice text;
    uint8_t *saved;
    struct tmp_stream *stream;
    const struct api_tmpl_piece *pieces;
    uint64_t offset;
    uint8_t *dst;
    uint32_t n;
};

struct tmpl_text {
    struct api_engine *engine;
    struct base_error *error;
    uint64_t name_len;
    struct tmp_stream stream;
};

static void tmpl_ctx(const struct tmpl_job *job, struct run_ctx *ctx)
{
    static const _Atomic uint32_t never;
    *ctx = (struct run_ctx){.runtime = job->engine->mem,
                            .account = job->engine->account,
                            .temp = job->engine->temp,
                            .pool = job->engine->pool,
                            .cancel = &never,
                            .error = job->error};
}

static cn_status tmpl_read(struct tmp_stream *stream, uint64_t offset, uint8_t *dst, uint32_t n)
{
    while (n > 0) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read_at(stream, offset, dst, n, &got));
        if (got == 0) return CN_ERR_CORRUPT_TEMP;
        offset += got;
        dst += got;
        n -= got;
    }
    return CN_OK;
}

static cn_status tmpl_name_equal(const struct tmpl_job *job, const struct api_tmpl *rec, bool *equal)
{
    struct run_ctx ctx;
    struct tmp_stream stream;
    uint8_t scratch[TMP_SAVED_BYTES];
    tmpl_ctx(job, &ctx);
    CN_TRY(tmp_stream_load(&ctx, rec->saved, &stream));
    cn_status status = CN_OK;
    bool same = true;
    for (uint64_t at = 0; status == CN_OK && same && at < job->name_len;) {
        uint8_t buf[TMPL_CHUNK];
        uint32_t n = job->name_len - at < TMPL_CHUNK ? (uint32_t)(job->name_len - at) : TMPL_CHUNK;
        status = tmpl_read(&stream, at, buf, n);
        if (status == CN_OK && memcmp(buf, job->name + at, n) != 0) same = false;
        at += n;
    }
    if (stream.status == CN_OK) tmp_stream_save(&stream, scratch);
    *equal = same;
    return status;
}

static cn_status tmpl_find_chain(struct tmpl_job *job)
{
    for (struct api_tmpl *rec = job->head; rec != nullptr; rec = rec->next) {
        if (rec->hash != job->hash || rec->name_len != job->name_len) continue;
        bool equal = false;
        CN_TRY(tmpl_name_equal(job, rec, &equal));
        if (equal) {
            job->found = rec;
            return CN_OK;
        }
    }
    return CN_OK;
}

static cn_status tmpl_store(struct tmpl_job *job)
{
    struct run_ctx ctx;
    struct tmp_stream stream;
    tmpl_ctx(job, &ctx);
    CN_TRY(tmp_stream_create(&ctx, TMP_REWINDABLE, &stream));
    cn_status status = tmp_stream_append(&stream, (cn_slice){.ptr = job->name, .len = job->name_len});
    if (status == CN_OK) status = tmp_stream_append(&stream, job->text);
    if (status == CN_OK) status = tmp_stream_seal(&stream);
    if (status == CN_OK) {
        tmp_stream_save(&stream, job->saved);
        return CN_OK;
    }
    tmp_stream_drop(&stream);
    return status;
}

static cn_status tmpl_close_all(struct tmpl_job *job)
{
    struct api_templates *table = &job->engine->templates;
    struct run_ctx ctx;
    cn_status result = CN_OK;
    tmpl_ctx(job, &ctx);
    for (uint32_t page = 0; page < API_TMPL_PAGES; page++) {
        if (table->pages[page] == nullptr) continue;
        for (uint32_t slot = 0; slot < API_TMPL_PAGE_BUCKETS; slot++) {
            for (struct api_tmpl *rec = table->pages[page][slot]; rec != nullptr; rec = rec->next) {
                struct tmp_stream stream;
                cn_status status = tmp_stream_load(&ctx, rec->saved, &stream);
                if (status == CN_OK) tmp_stream_drop(&stream);
                if (result == CN_OK) result = status;
            }
        }
    }
    return result;
}

/* The name, then each piece, in one temp stream sealed and saved: the layout tmpl_store writes. */
static cn_status tmpl_store_pieces(struct tmpl_job *job)
{
    struct run_ctx ctx;
    struct tmp_stream stream;
    tmpl_ctx(job, &ctx);
    CN_TRY(tmp_stream_create(&ctx, TMP_REWINDABLE, &stream));
    cn_status status = tmp_stream_append(&stream, (cn_slice){.ptr = job->name, .len = job->name_len});
    for (const struct api_tmpl_piece *piece = job->pieces; status == CN_OK && piece != nullptr; piece = piece->next)
        status = tmp_stream_append(&stream, (cn_slice){.ptr = (const uint8_t *)(piece + 1), .len = piece->len});
    if (status == CN_OK) status = tmp_stream_seal(&stream);
    if (status == CN_OK) {
        tmp_stream_save(&stream, job->saved);
        return CN_OK;
    }
    tmp_stream_drop(&stream);
    return status;
}

static cn_status tmpl_do(struct tmpl_job *job)
{
    switch (job->op) {
    case TMPL_FIND: return tmpl_find_chain(job);
    case TMPL_STORE: return tmpl_store(job);
    case TMPL_LOAD: {
        struct run_ctx ctx;
        tmpl_ctx(job, &ctx);
        return tmp_stream_load(&ctx, job->saved, job->stream);
    }
    case TMPL_READ: return tmpl_read(job->stream, job->offset, job->dst, job->n);
    case TMPL_STORE_PIECES: return tmpl_store_pieces(job);
    case TMPL_SAVE: tmp_stream_save(job->stream, job->saved); return CN_OK;
    case TMPL_DISCARD: {
        struct run_ctx ctx;
        struct tmp_stream stream;
        tmpl_ctx(job, &ctx);
        cn_status status = tmp_stream_load(&ctx, job->saved, &stream);
        if (status == CN_OK) tmp_stream_drop(&stream);
        return status;
    }
    case TMPL_CLOSE: return tmpl_close_all(job);
    }
    return CN_ERR_INTERNAL;
}

static enum sch_turn_result tmpl_turn(void *state, struct sch_wait_desc *, cn_status *status)
{
    *status = tmpl_do(state);
    return SCH_DONE;
}

/* The engine's account opens with a small grant, which the templates grow as the memory limit allows. Only the close
 * never retries: it allocates nothing and must not drop a stream twice. */
static cn_status tmpl_run(struct tmpl_job *job)
{
    for (;;) {
        base_error_set(job->error, CN_OK, 0, nullptr);
        cn_status status = api_task_run(job->engine->sch, tmpl_turn, job);
        if (status != CN_ERR_NO_GRANT || job->op == TMPL_CLOSE ||
            !mem_grant_grow(job->engine->mem, job->engine->account, 1))
            return status;
    }
}

static cn_status tmpl_alloc(struct api_engine *engine, uint32_t size, void **out)
{
    cn_status status = mem_chunk_alloc(&engine->chunk, size, 8, out);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(engine->mem, engine->account, 1))
        status = mem_chunk_alloc(&engine->chunk, size, 8, out);
    return status;
}

static uint64_t tmpl_hash(const uint8_t *name, uint64_t len)
{
    base_siphash state;
    base_siphash_init(&state, tmpl_key, 1, 3, false);
    if (len != 0) base_siphash_update(&state, name, len);
    return base_siphash_final(&state, nullptr);
}

/* Read under the table lock; records are only ever linked in front of their bucket. */
static struct api_tmpl *tmpl_head(struct api_engine *engine, uint64_t hash)
{
    struct api_templates *table = &engine->templates;
    uint64_t bucket = hash % TMPL_BUCKETS;
    os_mutex_lock(&table->lock);
    struct api_tmpl **slots = table->pages[bucket / API_TMPL_PAGE_BUCKETS];
    struct api_tmpl *head = slots == nullptr ? nullptr : slots[bucket % API_TMPL_PAGE_BUCKETS];
    os_mutex_unlock(&table->lock);
    return head;
}

static cn_status tmpl_find(struct api_engine *engine, const uint8_t *name, uint64_t name_len, struct api_tmpl **found,
                           struct base_error *error)
{
    uint64_t hash = tmpl_hash(name, name_len);
    struct tmpl_job job = {.op = TMPL_FIND,
                           .engine = engine,
                           .error = error,
                           .name = name,
                           .name_len = name_len,
                           .hash = hash,
                           .head = tmpl_head(engine, hash)};
    cn_status status = tmpl_run(&job);
    *found = job.found;
    return status;
}

static cn_status tmpl_insert(struct api_engine *engine, const uint8_t saved[TMP_SAVED_BYTES], uint64_t hash,
                             uint64_t name_len, uint64_t text_len, uint32_t lang, struct base_error *error)
{
    struct api_templates *table = &engine->templates;
    uint64_t bucket = hash % TMPL_BUCKETS;
    uint32_t page = (uint32_t)(bucket / API_TMPL_PAGE_BUCKETS), slot = (uint32_t)(bucket % API_TMPL_PAGE_BUCKETS);
    struct api_tmpl **slots = table->pages[page];
    void *object = nullptr;
    cn_status status = CN_OK;
    if (slots == nullptr) {
        uint32_t bytes = (uint32_t)(API_TMPL_PAGE_BUCKETS * sizeof(struct api_tmpl *));
        status = tmpl_alloc(engine, bytes, &object);
        if (status == CN_OK) {
            memset(object, 0, bytes);
            slots = object;
        }
    }
    if (status == CN_OK) status = tmpl_alloc(engine, sizeof(struct api_tmpl), &object);
    if (status != CN_OK) return base_error_set(error, status, 0, "no memory for the template");
    struct api_tmpl *rec = object;
    *rec = (struct api_tmpl){.hash = hash, .name_len = name_len, .text_len = text_len, .lang = lang};
    memcpy(rec->saved, saved, TMP_SAVED_BYTES);
    os_mutex_lock(&table->lock);
    rec->next = slots[slot];
    slots[slot] = rec;
    table->pages[page] = slots;
    table->count++;
    os_mutex_unlock(&table->lock);
    return CN_OK;
}

static cn_status tmpl_store_text(struct api_engine *engine, const uint8_t *name, uint64_t name_len, const char *text,
                                 uint64_t len, uint8_t saved[TMP_SAVED_BYTES], struct base_error *error)
{
    struct tmpl_job job = {.op = TMPL_STORE,
                           .engine = engine,
                           .error = error,
                           .name = name,
                           .name_len = name_len,
                           .text = {.ptr = (const uint8_t *)text, .len = len},
                           .saved = saved};
    return tmpl_run(&job);
}

static void tmpl_discard(struct api_engine *engine, uint8_t saved[TMP_SAVED_BYTES])
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    struct tmpl_job job = {.op = TMPL_DISCARD, .engine = engine, .error = &error, .saved = saved};
    (void)tmpl_run(&job);
}

/* Under the add lock: the name is new, the text parses and is read-only, and the text is stored with the record. */
static cn_status tmpl_add(struct api_runtime *runtime, struct api_engine *engine, uint32_t db_slot, uint32_t lang,
                          const char *name, uint64_t name_len, const char *text, uint64_t len, struct base_error *error)
{
    struct api_templates *table = &engine->templates;
    const uint8_t *bytes = (const uint8_t *)name;
    uint64_t hash = tmpl_hash(bytes, name_len);
    os_mutex_lock(&table->add);
    struct api_tmpl *existing = nullptr;
    cn_status status = tmpl_find(engine, bytes, name_len, &existing, error);
    if (status == CN_OK && existing != nullptr)
        status = base_error_set(error, CN_ERR_ARGUMENT, 0, "a template of this name is registered");
    if (status == CN_OK) {
        struct api_conn check = {.db_slot = db_slot};
        struct api_text source = {.bytes = text};
        struct api_stmt *stmt = nullptr;
        status = api_stmt_compile(runtime, &check, 0, lang, 0, len, api_text_copy, &source, &stmt, error);
        if (status == CN_OK && !stmt->read_only)
            status = base_error_set(error, CN_ERR_NOT_ALLOWED, 0, "a template must be read-only");
        if (stmt != nullptr) api_stmt_destroy(runtime, stmt);
    }
    uint8_t saved[TMP_SAVED_BYTES];
    if (status == CN_OK) status = tmpl_store_text(engine, bytes, name_len, text, len, saved, error);
    if (status == CN_OK) {
        status = tmpl_insert(engine, saved, hash, name_len, len, lang, error);
        if (status != CN_OK) tmpl_discard(engine, saved);
    }
    os_mutex_unlock(&table->add);
    return status;
}

/* A template added in pieces. Its name and text stay in the builder's own chunk until the end, where the text is
 * checked as a statement like tmpl_add does and the name and text are written to a temp stream in one job. The chunk is
 * freed with the handle, so an open builder holds no temp space. */
struct api_tmpl_builder {
    struct api_engine *engine;
    mem_account account;
    mem_chunk chunk;
    struct api_tmpl_piece *first, *last;
    uint8_t *name;
    uint8_t saved[TMP_SAVED_BYTES];
    uint64_t name_len;
    uint64_t hash;
    uint64_t text_len;
    uint32_t db_slot;
    uint32_t lang;
    bool failed;
};

/* The text of the pieces as the statement reads it: cur keeps the piece the last read ended in. */
struct tmpl_cursor {
    const struct api_tmpl_piece *first, *piece;
    uint64_t start;
};

static cn_status tmpl_piece_fill(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n)
{
    struct tmpl_cursor *cur = ctx;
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

static cn_status tmpl_chunk_alloc(mem_runtime *mem, mem_account account, mem_chunk *chunk, uint32_t size, void **out)
{
    cn_status status = mem_chunk_alloc(chunk, size, 8, out);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(mem, account, 1)) status = mem_chunk_alloc(chunk, size, 8, out);
    return status;
}

static cn_status tmpl_builder_new(struct api_runtime *runtime, struct api_engine *engine, uint32_t db_slot,
                                  uint32_t lang, const char *name, uint64_t name_len, struct api_tmpl_builder **out,
                                  struct base_error *error)
{
    *out = nullptr;
    if (name_len > MEM_CHUNK_ALLOC_MAX)
        return base_error_set(error, CN_ERR_MEMORY_LIMIT, 0,
                              "the template name is larger than the memory limit allows");
    mem_account account = 0;
    mem_chunk chunk = {0};
    void *object = nullptr, *name_mem = nullptr;
    cn_status status = buf_account_open(runtime->pool, 1, 2, &account);
    if (status == CN_OK) status = mem_chunk_init(runtime->mem, account, &chunk);
    if (status == CN_OK)
        status = tmpl_chunk_alloc(runtime->mem, account, &chunk, sizeof(struct api_tmpl_builder), &object);
    if (status == CN_OK)
        status = tmpl_chunk_alloc(runtime->mem, account, &chunk, (uint32_t)(name_len == 0 ? 1 : name_len), &name_mem);
    if (status == CN_OK) {
        struct api_tmpl_builder *b = object;
        if (name_len != 0) memcpy(name_mem, name, name_len);
        *b = (struct api_tmpl_builder){.engine = engine,
                                       .account = account,
                                       .chunk = chunk,
                                       .name = name_mem,
                                       .name_len = name_len,
                                       .hash = tmpl_hash((const uint8_t *)name, name_len),
                                       .db_slot = db_slot,
                                       .lang = lang};
        *out = b;
        return CN_OK;
    }
    mem_chunk_deinit(&chunk);
    mem_account_close(runtime->mem, account);
    return base_error_set(error, status, 0, "no memory for the template");
}

void api_tmpl_builder_destroy(struct api_runtime *runtime, void *object)
{
    struct api_tmpl_builder *b = object;
    mem_account account = b->account;
    mem_chunk chunk = b->chunk;
    mem_chunk_deinit(&chunk);
    mem_account_close(runtime->mem, account);
}

static cn_status tmpl_builder_begin(struct api_runtime *runtime, struct api_engine *engine, uint32_t db_slot,
                                    uint32_t lang, const char *name, uint64_t name_len, cn_stmt_builder *out,
                                    struct base_error *error)
{
    struct api_tmpl *existing = nullptr;
    cn_status status = tmpl_find(engine, (const uint8_t *)name, name_len, &existing, error);
    if (status == CN_OK && existing != nullptr)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a template of this name is registered");
    if (status != CN_OK) return status;
    struct api_tmpl_builder *b = nullptr;
    status = tmpl_builder_new(runtime, engine, db_slot, lang, name, name_len, &b, error);
    if (status != CN_OK) return status;
    status = api_handle_new(runtime, CN_KIND_STMT_BUILDER, b, db_slot, &out->v);
    if (status != CN_OK) {
        api_tmpl_builder_destroy(runtime, b);
        return base_error_set(error, status, 0, "the handle table is full");
    }
    return CN_OK;
}

/* Each piece is cut into pieces of API_TEXT_PIECE bytes, so every allocation fits a chunk. */
static cn_status tmpl_builder_append(struct api_tmpl_builder *b, const char *text, uint64_t len,
                                     struct base_error *error)
{
    for (uint64_t at = 0; at < len;) {
        uint32_t n = len - at < API_TEXT_PIECE ? (uint32_t)(len - at) : API_TEXT_PIECE;
        void *object = nullptr;
        cn_status status = tmpl_chunk_alloc(b->engine->mem, b->account, &b->chunk,
                                            (uint32_t)sizeof(struct api_tmpl_piece) + n, &object);
        if (status != CN_OK) {
            b->failed = true;
            return base_error_set(error, status, 0, "no memory for the template text");
        }
        struct api_tmpl_piece *piece = object;
        *piece = (struct api_tmpl_piece){.len = n};
        memcpy(piece + 1, text + at, n);
        if (b->last == nullptr)
            b->first = piece;
        else
            b->last->next = piece;
        b->last = piece;
        b->text_len += n;
        at += n;
    }
    return CN_OK;
}

/* Under the add lock, as tmpl_add: the name is new, the text parses and is read-only, and the record is inserted. */
static cn_status tmpl_builder_end(struct api_runtime *runtime, struct api_tmpl_builder *b, struct base_error *error)
{
    struct api_engine *engine = b->engine;
    struct api_templates *table = &engine->templates;
    os_mutex_lock(&table->add);
    struct api_tmpl *existing = nullptr;
    cn_status status = CN_OK;
    if (b->failed)
        status = base_error_set(error, CN_ERR_MISUSE, 0, "an earlier append of this template failed");
    else
        status = tmpl_find(engine, b->name, b->name_len, &existing, error);
    if (status == CN_OK && existing != nullptr)
        status = base_error_set(error, CN_ERR_ARGUMENT, 0, "a template of this name is registered");
    if (status == CN_OK) {
        struct tmpl_cursor cursor = {.first = b->first, .piece = b->first};
        struct api_conn check = {.db_slot = b->db_slot};
        struct api_stmt *stmt = nullptr;
        status = api_stmt_compile(runtime, &check, 0, b->lang, 0, b->text_len, tmpl_piece_fill, &cursor, &stmt, error);
        if (status == CN_OK && !stmt->read_only)
            status = base_error_set(error, CN_ERR_NOT_ALLOWED, 0, "a template must be read-only");
        if (stmt != nullptr) api_stmt_destroy(runtime, stmt);
    }
    bool stored = false;
    if (status == CN_OK) {
        struct tmpl_job store = {.op = TMPL_STORE_PIECES,
                                 .engine = engine,
                                 .error = error,
                                 .name = b->name,
                                 .name_len = b->name_len,
                                 .pieces = b->first,
                                 .saved = b->saved};
        status = tmpl_run(&store);
        stored = status == CN_OK;
    }
    if (status == CN_OK) status = tmpl_insert(engine, b->saved, b->hash, b->name_len, b->text_len, b->lang, error);
    if (status != CN_OK && stored) tmpl_discard(engine, b->saved);
    os_mutex_unlock(&table->add);
    return status;
}

cn_status cn_template_add_begin(cn_db handle, const char *name, uint64_t name_len, uint32_t lang, cn_stmt_builder *out,
                                cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr || (name == nullptr && name_len != 0)) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null, or name is null with a length");
        return api_error_out(err, &error);
    }
    out->v = 0;
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_DB, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the database handle is closed");
    } else {
        struct api_db *database = object;
        status =
            tmpl_builder_begin(runtime, database->engine, api_slot_of(handle.v), lang, name, name_len, out, &error);
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return api_error_out(err, &error);
}

cn_status cn_template_add_append(cn_stmt_builder handle, const char *text, uint64_t len, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (text == nullptr && len != 0) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "text is null with a length");
        return api_error_out(err, &error);
    }
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_STMT_BUILDER, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the template builder is closed");
    } else {
        status = tmpl_builder_append(object, text, len, &error);
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return api_error_out(err, &error);
}

cn_status cn_template_add_end(cn_stmt_builder handle, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_STMT_BUILDER, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the template builder is closed");
        api_leave();
        return api_error_out(err, &error);
    }
    status = tmpl_builder_end(runtime, object, &error);
    if (status != CN_OK && error.code != status) base_error_set(&error, status, 0, "the template could not be added");
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    (void)api_handle_close(handle.v, CN_KIND_STMT_BUILDER, nullptr);
    return api_error_out(err, &error);
}

void api_templates_open(struct api_engine *engine)
{
    os_mutex_init(&engine->templates.add, OS_RANK_COMMIT_QUEUE);
    os_mutex_init(&engine->templates.lock, OS_RANK_TXN_TABLES);
}

void api_templates_close(struct api_engine *engine)
{
    struct api_templates *table = &engine->templates;
    if (table->count != 0) {
        struct base_error error;
        base_error_set(&error, CN_OK, 0, nullptr);
        struct tmpl_job job = {.op = TMPL_CLOSE, .engine = engine, .error = &error};
        (void)tmpl_run(&job);
    }
    os_mutex_deinit(&table->lock);
    os_mutex_deinit(&table->add);
}

cn_status cn_template_add(cn_db handle, const char *name, uint64_t name_len, uint32_t lang, const char *text,
                          uint64_t len, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if ((name == nullptr && name_len != 0) || (text == nullptr && len != 0)) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "name or text is null with a length");
        return api_error_out(err, &error);
    }
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_DB, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the database handle is closed");
    } else {
        struct api_db *database = object;
        status = tmpl_add(runtime, database->engine, api_slot_of(handle.v), lang, name, name_len, text, len, &error);
        if (status != CN_OK && error.code != status)
            base_error_set(&error, status, 0, "the template could not be added");
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return api_error_out(err, &error);
}

static void tmpl_fill_release(struct tmpl_text *text, struct base_error *error)
{
    uint8_t scratch[TMP_SAVED_BYTES];
    struct tmpl_job job = {
        .op = TMPL_SAVE, .engine = text->engine, .error = error, .stream = &text->stream, .saved = scratch};
    (void)tmpl_run(&job);
}

static cn_status tmpl_fill(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n)
{
    struct tmpl_text *text = ctx;
    struct tmpl_job job = {.op = TMPL_READ,
                           .engine = text->engine,
                           .error = text->error,
                           .stream = &text->stream,
                           .offset = text->name_len + offset,
                           .dst = dst,
                           .n = n};
    return tmpl_run(&job);
}

static cn_status tmpl_prepare_on(struct api_runtime *runtime, struct api_conn *conn, uint32_t conn_slot,
                                 const char *name, uint64_t name_len, cn_stmt *out, struct base_error *error)
{
    if (conn->dead)
        return base_error_set(error, CN_ERR_MISUSE, 0, "the connection's commit outcome is unknown: disconnect");
    struct api_engine *engine = ((struct api_db *)api_slot_at(runtime, conn->db_slot)->object)->engine;
    struct api_tmpl *rec = nullptr;
    cn_status status = tmpl_find(engine, (const uint8_t *)name, name_len, &rec, error);
    if (status == CN_OK && rec == nullptr)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "no template of this name is registered");
    if (status != CN_OK) return status;
    struct tmpl_text text = {.engine = engine, .error = error, .name_len = rec->name_len};
    struct tmpl_job load = {
        .op = TMPL_LOAD, .engine = engine, .error = error, .stream = &text.stream, .saved = rec->saved};
    status = tmpl_run(&load);
    if (status != CN_OK) return status;
    struct api_stmt *stmt = nullptr;
    status = api_stmt_compile(runtime, conn, conn_slot, rec->lang, 0, rec->text_len, tmpl_fill, &text, &stmt, error);
    tmpl_fill_release(&text, error);
    if (status != CN_OK) return status;
    status = api_handle_new(runtime, CN_KIND_STMT, stmt, conn_slot, &out->v);
    if (status != CN_OK) {
        api_stmt_destroy(runtime, stmt);
        return base_error_set(error, status, 0, "the handle table is full");
    }
    return CN_OK;
}

cn_status cn_template_prepare(cn_conn handle, const char *name, uint64_t name_len, cn_stmt *out, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr || (name == nullptr && name_len != 0)) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null, or name is null with a length");
        return api_error_out(err, &error);
    }
    out->v = 0;
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_CONN, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the handle is closed");
    } else {
        struct api_conn *conn = object;
        status = api_call_begin(conn);
        if (status != CN_OK) {
            base_error_set(&error, status, 0, "another call runs on this connection");
        } else {
            atomic_store_explicit(&conn->state, CN_PROGRESS_COMPILING, memory_order_relaxed);
            status = tmpl_prepare_on(runtime, conn, api_slot_of(handle.v), name, name_len, out, &error);
            if (status != CN_OK && error.code != status)
                base_error_set(&error, status, 0, "the template could not be prepared");
            api_call_end(conn);
        }
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return api_error_out(err, &error);
}
