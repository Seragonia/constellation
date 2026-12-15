/* Statement templates: read-only statements a host registers per open database and prepares by name. The name and
 * the text of a template live in one temp stream, kept as its saved bytes; the records sit in buckets of pages keyed by
 * the SipHash of the name, and a lookup compares the full name. */
#include "api_builder.h"

enum : uint64_t { TMPL_BUCKETS = (uint64_t)API_TMPL_PAGES * API_TMPL_PAGE_BUCKETS };
enum : uint32_t { TMPL_CHUNK = 1024 };

static const uint8_t tmpl_key[16] = {'c', 'n', '-', 't', 'e', 'm', 'p', 'l', 'a', 't', 'e', '-', 'k', 'e', 'y', '1'};

struct api_tmpl {
    struct api_tmpl *next;
    struct api_tmpl *added; /* the next template added */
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
    const struct api_pieces *name_pieces;
    const struct api_pieces *pieces;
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
    struct api_pieces_cursor cursor = {0};
    if (job->name_pieces != nullptr) api_pieces_cursor_init(&cursor, job->name_pieces);
    cn_status status = CN_OK;
    bool same = true;
    for (uint64_t at = 0; status == CN_OK && same && at < job->name_len;) {
        uint8_t buf[TMPL_CHUNK], want[TMPL_CHUNK];
        uint32_t n = job->name_len - at < TMPL_CHUNK ? (uint32_t)(job->name_len - at) : TMPL_CHUNK;
        status = tmpl_read(&stream, at, buf, n);
        if (status == CN_OK && job->name_pieces != nullptr)
            status = api_pieces_fill(&cursor, at, want, n);
        else if (status == CN_OK)
            memcpy(want, job->name + at, n);
        if (status == CN_OK && memcmp(buf, want, n) != 0) same = false;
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

static cn_status tmpl_append_list(struct tmp_stream *stream, const struct api_pieces *list)
{
    cn_status status = CN_OK;
    for (const struct api_piece *piece = list->first; status == CN_OK && piece != nullptr; piece = piece->next)
        status = tmp_stream_append(stream, (cn_slice){.ptr = (const uint8_t *)(piece + 1), .len = piece->len});
    return status;
}

/* The name, then the text, in one temp stream sealed and saved: the layout tmpl_store writes. */
static cn_status tmpl_store_pieces(struct tmpl_job *job)
{
    struct run_ctx ctx;
    struct tmp_stream stream;
    tmpl_ctx(job, &ctx);
    CN_TRY(tmp_stream_create(&ctx, TMP_REWINDABLE, &stream));
    cn_status status = tmpl_append_list(&stream, job->name_pieces);
    if (status == CN_OK) status = tmpl_append_list(&stream, job->pieces);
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
    if (table->last != nullptr) table->last->added = rec;
    else table->first = rec;
    table->last = rec;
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
        status = api_stmt_compile(runtime, &check, 0, lang, 0, len, api_text_copy, &source, nullptr, &stmt, error);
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

/* The hash of a name held in pieces: the same SipHash as tmpl_hash of the whole name. */
static uint64_t tmpl_hash_pieces(const struct api_pieces *name)
{
    base_siphash state;
    base_siphash_init(&state, tmpl_key, 1, 3, false);
    for (const struct api_piece *piece = name->first; piece != nullptr; piece = piece->next)
        base_siphash_update(&state, (const uint8_t *)(piece + 1), piece->len);
    return base_siphash_final(&state, nullptr);
}

static cn_status tmpl_find_pieces(struct api_engine *engine, const struct api_pieces *name, struct api_tmpl **found,
                                  struct base_error *error)
{
    uint64_t hash = tmpl_hash_pieces(name);
    struct tmpl_job job = {.op = TMPL_FIND,
                           .engine = engine,
                           .error = error,
                           .name_pieces = name,
                           .name_len = name->len,
                           .hash = hash,
                           .head = tmpl_head(engine, hash)};
    cn_status status = tmpl_run(&job);
    *found = job.found;
    return status;
}

/* A template added in pieces: its name and text are appended to a builder's lists. The end checks the text as tmpl_add
 * does and stores the name and text in one temp stream, under the add lock. */
static cn_status tmpl_builder_begin(struct api_runtime *runtime, struct api_engine *engine, uint32_t db_slot,
                                    uint32_t lang, const char *name, uint64_t name_len, cn_stmt_builder *out,
                                    struct base_error *error)
{
    struct api_tmpl *existing = nullptr;
    cn_status status = tmpl_find(engine, (const uint8_t *)name, name_len, &existing, error);
    if (status == CN_OK && existing != nullptr)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a template of this name is registered");
    if (status != CN_OK) return status;
    struct api_builder *b = nullptr;
    status = api_builder_new(runtime, engine, API_BUILDER_TEMPLATE, &b, error);
    if (status != CN_OK) return status;
    b->lang = lang;
    b->parent = db_slot;
    status = api_builder_append(b, &b->name, (const uint8_t *)name, name_len, error);
    if (status == CN_OK) status = api_handle_new(runtime, CN_KIND_STMT_BUILDER, b, db_slot, &out->v);
    if (status != CN_OK) {
        api_builder_destroy(runtime, b);
        return base_error_set(error, status, 0, "the template builder could not be opened");
    }
    return CN_OK;
}

/* Under the add lock, as tmpl_add: the name is new, the text parses and is read-only, and the record is inserted. */
static cn_status tmpl_builder_end(struct api_runtime *runtime, struct api_builder *b, struct base_error *error)
{
    struct api_engine *engine = b->engine;
    struct api_templates *table = &engine->templates;
    uint64_t hash = tmpl_hash_pieces(&b->name);
    os_mutex_lock(&table->add);
    struct api_tmpl *existing = nullptr;
    cn_status status = CN_OK;
    if (b->failed)
        status = base_error_set(error, CN_ERR_MISUSE, 0, "an earlier append of this template failed");
    else
        status = tmpl_find_pieces(engine, &b->name, &existing, error);
    if (status == CN_OK && existing != nullptr)
        status = base_error_set(error, CN_ERR_ARGUMENT, 0, "a template of this name is registered");
    if (status == CN_OK) {
        struct api_pieces_cursor cursor;
        api_pieces_cursor_init(&cursor, &b->text);
        struct api_conn check = {.db_slot = b->parent};
        struct api_stmt *stmt = nullptr;
        status = api_stmt_compile(runtime, &check, 0, b->lang, 0, b->text.len, api_pieces_fill, &cursor, nullptr, &stmt, error);
        if (status == CN_OK && !stmt->read_only)
            status = base_error_set(error, CN_ERR_NOT_ALLOWED, 0, "a template must be read-only");
        if (stmt != nullptr) api_stmt_destroy(runtime, stmt);
    }
    uint8_t saved[TMP_SAVED_BYTES];
    bool stored = false;
    if (status == CN_OK) {
        struct tmpl_job store = {.op = TMPL_STORE_PIECES,
                                 .engine = engine,
                                 .error = error,
                                 .name_pieces = &b->name,
                                 .name_len = b->name.len,
                                 .pieces = &b->text,
                                 .saved = saved};
        status = tmpl_run(&store);
        stored = status == CN_OK;
    }
    if (status == CN_OK) status = tmpl_insert(engine, saved, hash, b->name.len, b->text.len, b->lang, error);
    if (status != CN_OK && stored) tmpl_discard(engine, saved);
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
        struct api_builder *b = object;
        if (b->kind != API_BUILDER_TEMPLATE)
            base_error_set(&error, CN_ERR_MISUSE, 0, "this builder adds a statement: use cn_prepare_append");
        else if (b->failed)
            base_error_set(&error, CN_ERR_MISUSE, 0, "an earlier append of this template failed");
        else
            status = api_builder_append(b, &b->text, (const uint8_t *)text, len, &error);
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
    struct api_builder *b = object;
    if (b->kind != API_BUILDER_TEMPLATE) {
        base_error_set(&error, CN_ERR_MISUSE, 0, "this builder adds a statement: end it with cn_prepare_end");
        api_release(runtime, api_slot_of(handle.v));
        api_leave();
        return api_error_out(err, &error);
    }
    status = tmpl_builder_end(runtime, b, &error);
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
    status = api_stmt_compile(runtime, conn, conn_slot, rec->lang, 0, rec->text_len, tmpl_fill, &text, nullptr, &stmt, error);
    tmpl_fill_release(&text, error);
    if (status != CN_OK) return status;
    stmt->from_template = true;
    status = api_handle_new(runtime, CN_KIND_STMT, stmt, conn_slot, &out->v);
    if (status != CN_OK) {
        api_stmt_destroy(runtime, stmt);
        return base_error_set(error, status, 0, "the handle table is full");
    }
    return CN_OK;
}

/* cn_template_list: the templates as one list parameter of [name, language, text] items, bound through a value writer
 * and returned by an internal statement of the connection, in the order they were added. */
static const char tmpl_list_text[] = "UNWIND $t AS r RETURN r[0] AS name, r[1] AS language, r[2] AS text";

static const char *tmpl_lang_name(uint32_t lang)
{
    static const char *const names[] = {"", "opencypher", "gql", "", "gremlin", "sparql", "graphql"};
    return lang < sizeof names / sizeof names[0] ? names[lang] : "";
}

static cn_status tmpl_list_string(cn_value_writer w, const uint8_t *bytes, uint64_t len)
{
    return cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_STRING, .u.bytes = {.ptr = bytes, .len = len}});
}

/* len bytes of the record's stream from offset, as one string item. */
static cn_status tmpl_list_part(struct tmpl_text *text, uint64_t offset, uint64_t len, cn_value_writer w)
{
    cn_status status = cn_value_writer_scalar(
        w, &(cn_value){.type = CN_TYPE_STRING, .flags = CN_VALUE_LARGE, .u.bytes.len = len});
    uint8_t piece[3072];
    for (uint64_t at = 0; status == CN_OK && at < len;) {
        uint32_t n = len - at < sizeof piece ? (uint32_t)(len - at) : (uint32_t)sizeof piece;
        struct tmpl_job job = {.op = TMPL_READ,
                               .engine = text->engine,
                               .error = text->error,
                               .stream = &text->stream,
                               .offset = offset + at,
                               .dst = piece,
                               .n = n};
        status = tmpl_run(&job);
        if (status == CN_OK) status = cn_value_writer_bytes(w, piece, n);
        at += n;
    }
    return status;
}

static cn_status tmpl_list_item(struct api_engine *engine, struct api_tmpl *rec, cn_value_writer w,
                                struct base_error *error)
{
    struct tmpl_text text = {.engine = engine, .error = error, .name_len = rec->name_len};
    struct tmpl_job load = {
        .op = TMPL_LOAD, .engine = engine, .error = error, .stream = &text.stream, .saved = rec->saved};
    CN_TRY(tmpl_run(&load));
    const char *lang = tmpl_lang_name(rec->lang);
    cn_status status = cn_value_writer_begin(w, CN_VE_LIST_BEGIN);
    if (status == CN_OK) status = tmpl_list_part(&text, 0, rec->name_len, w);
    if (status == CN_OK) status = tmpl_list_string(w, (const uint8_t *)lang, strlen(lang));
    if (status == CN_OK) status = tmpl_list_part(&text, rec->name_len, rec->text_len, w);
    if (status == CN_OK) status = cn_value_writer_end(w);
    tmpl_fill_release(&text, error);
    return status;
}

/* Records are linked at the end of the added list and freed only at close, so the list read from its head stays
 * valid; a template added during the walk may be listed or not. */
static cn_status tmpl_list_bind(struct api_engine *engine, cn_stmt stmt, struct base_error *error)
{
    struct api_templates *table = &engine->templates;
    cn_value_writer w = {0};
    cn_status status = cn_bind_value_begin(stmt, "t", 1, &w);
    if (status == CN_OK) status = cn_value_writer_begin(w, CN_VE_LIST_BEGIN);
    os_mutex_lock(&table->lock);
    struct api_tmpl *rec = table->first;
    os_mutex_unlock(&table->lock);
    while (status == CN_OK && rec != nullptr) {
        status = tmpl_list_item(engine, rec, w, error);
        os_mutex_lock(&table->lock);
        rec = rec->added;
        os_mutex_unlock(&table->lock);
    }
    if (status == CN_OK) status = cn_value_writer_end(w);
    if (status != CN_OK) (void)cn_value_writer_close(w);
    if (status != CN_OK && error->code != status)
        base_error_set(error, status, 0, "the template list could not be built");
    return status;
}

/* The internal statement, compiled on the connection whatever its restriction: listing runs no free text. */
static cn_status tmpl_list_prepare(cn_conn handle, cn_stmt *stmt, struct api_engine **engine, struct base_error *error)
{
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK)
        return base_error_set(error, status, 0, "no open database runs in this process, or a wrong thread called");
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_CONN, &object);
    if (status != CN_OK) {
        api_leave();
        return base_error_set(error, status, 0, "the handle is closed");
    }
    struct api_conn *conn = object;
    status = api_call_begin(conn);
    if (status != CN_OK) {
        base_error_set(error, status, 0, "another call runs on this connection");
    } else if (conn->dead) {
        status = base_error_set(error, CN_ERR_MISUSE, 0, "the connection's commit outcome is unknown: disconnect");
    } else {
        *engine = ((struct api_db *)api_slot_at(runtime, conn->db_slot)->object)->engine;
        struct api_text source = {.bytes = tmpl_list_text};
        struct api_stmt *object_stmt = nullptr;
        status = api_stmt_compile(runtime, conn, api_slot_of(handle.v), CN_LANG_OPENCYPHER, 0,
                                  sizeof tmpl_list_text - 1, api_text_copy, &source, nullptr, &object_stmt, error);
        if (status == CN_OK) {
            status = api_handle_new(runtime, CN_KIND_STMT, object_stmt, api_slot_of(handle.v), &stmt->v);
            if (status != CN_OK) {
                api_stmt_destroy(runtime, object_stmt);
                base_error_set(error, status, 0, "the handle table is full");
            }
        }
    }
    if (status != CN_ERR_BUSY_CONNECTION) api_call_end(conn);
    api_release(runtime, api_slot_of(handle.v));
    api_leave();
    return status;
}

cn_status cn_template_list(cn_conn handle, cn_result *out, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    out->v = 0;
    cn_stmt stmt = {0};
    struct api_engine *engine = nullptr;
    cn_status status = tmpl_list_prepare(handle, &stmt, &engine, &error);
    if (status != CN_OK) return api_error_out(err, &error);
    status = tmpl_list_bind(engine, stmt, &error);
    if (status == CN_OK) {
        status = cn_execute(stmt, out, err);
        (void)cn_stmt_close(stmt);
        return status;
    }
    (void)cn_stmt_close(stmt);
    return api_error_out(err, &error);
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
