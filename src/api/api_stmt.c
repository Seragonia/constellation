/* Statements and results: compile through lang and opt, run through exec as worker tasks while the calling thread
 * waits, and commit or roll back the transaction the statement ran in. */
#include <stdio.h>

#include "api_cli.h"
#include "api_stmt.h"
#include "pc.h"
#include "store.h"

enum run_phase : uint8_t { PH_OPEN = 0, PH_LANG, PH_OPT, PH_FRESH, PH_START, PH_EXEC, PH_COMMIT, PH_DELIVER };

/* Device and row constants, used until the database settings carry measured ones. */
static const struct opt_costs run_costs = {100, 3221.225472, 2147.483648, 0.05, 0.2};

static_assert(sizeof(struct lang_compile) <= MEM_CHUNK_ALLOC_MAX);
static_assert(sizeof(struct api_run) <= MEM_CHUNK_ALLOC_MAX);

static struct api_engine *conn_engine(struct api_runtime *runtime, const struct api_conn *conn)
{
    return ((struct api_db *)api_slot_at(runtime, conn->db_slot)->object)->engine;
}

/* The slabs a new execution asks for. The parked floor stays free where it can: a statement that took all there is
 * could not get its grant back while another result is parked. */
static uint32_t run_want(mem_runtime *mem)
{
    const uint32_t most = mem_admit_preview(mem, MEM_STATEMENT_MIN_SLABS, API_RUN_WANT + MEM_PARKED_FLOOR_SLABS);
    return most < MEM_STATEMENT_MIN_SLABS + MEM_PARKED_FLOOR_SLABS ? MEM_STATEMENT_MIN_SLABS
                                                                   : most - MEM_PARKED_FLOOR_SLABS;
}

/* A leading EXPLAIN or PROFILE word of an openCypher text, as its cn_prepare flag. The word becomes blanks, so the
 * offsets of errors stay those of the text given. */
static uint32_t text_prefix_flag(uint8_t *text, uint64_t len)
{
    static const char *const words[] = {"EXPLAIN", "PROFILE"};
    uint64_t at = 0;
    while (at < len && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r')) at++;
    for (uint32_t w = 0; w < 2; w++) {
        uint64_t n = strlen(words[w]), i = 0;
        while (i < n && at + i < len && (text[at + i] & ~0x20) == words[w][i]) i++;
        uint8_t next = at + n < len ? text[at + n] : 0;
        if (i < n || (next != ' ' && next != '\t' && next != '\n' && next != '\r')) continue;
        memset(text + at, ' ', n);
        return w == 0 ? CN_EXPLAIN : CN_PROFILE;
    }
    return 0;
}

/* The statement text, piece by piece. */
static cn_status text_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    uint8_t *const *pieces = src->ctx;
    uint64_t left = src->len - off;
    uint32_t take = left < cap ? (uint32_t)left : cap;
    for (uint32_t done = 0; done < take;) {
        uint64_t at = off + done;
        uint32_t in_piece = API_TEXT_PIECE - (uint32_t)(at % API_TEXT_PIECE);
        uint32_t part = take - done < in_piece ? take - done : in_piece;
        memcpy(dst + done, pieces[at / API_TEXT_PIECE] + at % API_TEXT_PIECE, part);
        done += part;
    }
    *n = take;
    return CN_OK;
}

static cn_status spilled_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct api_stmt *stmt = src->ctx;
    *n = 0;
    if (off < API_TEXT_PIECE) {
        uint32_t left = API_TEXT_PIECE - (uint32_t)off;
        *n = cap < left ? cap : left;
        memcpy(dst, stmt->pieces[0] + off, *n);
        if (*n == cap) return CN_OK;
    }
    uint32_t got = 0;
    CN_TRY(tmp_stream_read_at(&stmt->tail, off + *n - API_TEXT_PIECE, dst + *n, cap - *n, &got));
    *n += got;
    return CN_OK;
}

/* A failed commit's error, the same for cn_commit, an autocommit statement and GQL's COMMIT: CN_COMMIT_UNKNOWN keeps
 * the token, since the transaction may have committed and only cn_commit_outcome after a reopen tells. */
static cn_status commit_error(struct base_error *error, cn_status status, bool open, const uint8_t token[32])
{
    base_error_set(error, status, 0,
                   open ? "the commit could not start and the transaction is still open"
                   : status == CN_COMMIT_UNKNOWN
                       ? "the engine halted during the commit: ask cn_commit_outcome after reopening"
                   : status == CN_ERR_TXN_ABORTED ? "the transaction was abort-only or expired and rolled back"
                                                  : "the commit failed and the transaction rolled back");
    error->phase = CN_PHASE_COMMIT;
    if (status == CN_COMMIT_UNKNOWN) memcpy(error->token, token, sizeof error->token);
    return status;
}

/* A connection's read-only transaction stays the view of its runs' batches after it ends: the connection and those
 * runs form a ring, and whichever leaves last ends the transaction. */
static void view_join(struct api_runtime *runtime, struct api_link *ring, struct api_link *link)
{
    os_mutex_lock(&runtime->lock);
    if (ring->next == nullptr) ring->next = ring->prev = ring;
    link->prev = ring;
    link->next = ring->next;
    ring->next->prev = link;
    ring->next = link;
    os_mutex_unlock(&runtime->lock);
}

/* True when no other member keeps the transaction. */
static bool view_leave(struct api_runtime *runtime, struct api_link *link)
{
    os_mutex_lock(&runtime->lock);
    bool last = link->next == nullptr || link->next == link;
    if (link->next != nullptr) {
        link->prev->next = link->next;
        link->next->prev = link->prev;
        link->next = link->prev = nullptr;
    }
    os_mutex_unlock(&runtime->lock);
    return last;
}

/* The run's error for status: what the failing layer wrote, or a plain sentence when it wrote none. */
static cn_status run_error(struct api_run *run, cn_status status, uint32_t phase)
{
    // The grant statuses never reach the host: a shortage that no layer put into words comes from the limit.
    cn_status raw = status;
    if (status == CN_ERR_NO_GRANT || status == CN_ERR_NO_FRAME) status = CN_ERR_MEMORY_LIMIT;
    if (status == CN_ERR_DISK_FULL && run->engine->in_memory) status = CN_ERR_TEMP_FULL;
    if (status != raw && run->error.code == raw) run->error.code = status;
    if (run->error.code != status) {
        const char *message;
        switch (status) {
        case CN_ERR_CANCELLED: message = "the statement was cancelled"; break;
        case CN_ERR_CONFLICT: message = "transaction conflict with another writer"; break;
        case CN_ERR_ENTITY_NOT_FOUND: message = "the node or relationship no longer exists"; break;
        case CN_ERR_MEMORY_LIMIT: message = "memory limit reached"; break;
        case CN_ERR_TEMP_FULL: message = "temp space limit reached"; break;
        case CN_ERR_CORRUPT_PAGE: message = "a database page is corrupt"; break;
        case CN_ERR_CORRUPT_LOG: message = "the database log is corrupt"; break;
        case CN_ERR_TYPE: message = "a value has the wrong type"; break;
        case CN_ERR_TXN_ABORTED: message = "an earlier statement of the transaction failed: roll it back"; break;
        case CN_ERR_DISK_FULL: message = "the disk that holds the database file is full"; break;
        default: message = "the statement failed"; break;
        }
        char full[96];
        if (status == CN_ERR_DISK_FULL && run->engine->options.max_file_bytes != 0) {
            snprintf(full, sizeof full, "the database file reached max_file_bytes (%llu bytes) or its disk is full",
                     (unsigned long long)run->engine->options.max_file_bytes);
            message = full;
        }
        base_error_set(&run->error, status, 0, message);
    }
    if (run->error.phase == 0) run->error.phase = phase;
    return status;
}

/* The sentence of a runtime error for which neither the raising layer nor the language map wrote one. */
static const char *const detail_text[EXEC_DETAIL_COUNT] = {
    [EXEC_DETAIL_INT_OVERFLOW] = "integer overflow",
    [EXEC_DETAIL_DIV_ZERO] = "division by zero",
    [EXEC_DETAIL_ROW_COUNT_NEGATIVE] = "a row count is negative",
    [EXEC_DETAIL_ROW_COUNT_NOT_INTEGER] = "a row count is not an integer",
    [EXEC_DETAIL_ARG_TYPE] = "an argument has the wrong type",
    [EXEC_DETAIL_ARG_VALUE] = "an argument has an invalid value",
    [EXEC_DETAIL_NUMBER_OUT_OF_RANGE] = "a number is out of range",
    [EXEC_DETAIL_MAP_KEY_NOT_STRING] = "a map key is not a string",
    [EXEC_DETAIL_INDEX_NOT_INTEGER] = "a list index is not an integer",
    [EXEC_DETAIL_OPERAND_TYPE] = "an operand has the wrong type",
    [EXEC_DETAIL_PROPERTY_TYPE] = "a property value has a type that cannot be stored",
    [EXEC_DETAIL_DELETED_ENTITY] = "the node or relationship was deleted",
    [EXEC_DETAIL_MERGE_NULL] = "MERGE cannot match a null property value",
    [EXEC_DETAIL_DELETE_CONNECTED] = "a node to delete still has relationships; use DETACH DELETE",
    [EXEC_DETAIL_UNIQUE] = "a uniqueness constraint is violated",
    [EXEC_DETAIL_NOT_NULL] = "a not-null constraint is violated",
    [EXEC_DETAIL_FOREIGN_KEY] = "a foreign key constraint is violated",
    [EXEC_DETAIL_ENDPOINT_LABEL] = "a relationship endpoint lacks the label its constraint requires",
    [EXEC_DETAIL_PROCEDURE_RESULT] = "a procedure returned an invalid result",
    [EXEC_DETAIL_REGEX_SYNTAX] = "invalid regular expression",
    [EXEC_DETAIL_NO_VALUE] = "no value",
    [EXEC_DETAIL_BULK_OVERFLOW] = "a bulk count overflows",
    [EXEC_DETAIL_MANDATORY_NO_MATCH] = "a mandatory match found nothing",
    [EXEC_DETAIL_NON_NULL_FIELD] = "a non-null field is null",
    [EXEC_DETAIL_FIELD_INT_RANGE] = "a field's integer is out of range",
    [EXEC_DETAIL_FIELD_CARDINALITY] = "a field has the wrong cardinality",
    [EXEC_DETAIL_FILE_ACCESS] = "file access is not allowed",
    [EXEC_DETAIL_FLOAT_OVERFLOW] = "float overflow",
    [EXEC_DETAIL_TEMPORAL_RANGE] = "a temporal value is out of range",
    [EXEC_DETAIL_UNKNOWN_ZONE] = "unknown time zone",
    [EXEC_DETAIL_HOST_FUNCTION] = "a host function failed",
    [EXEC_DETAIL_PROCEDURE_FAILED] = "a procedure failed",
    [EXEC_DETAIL_PARAMETER_MISSING] = "a parameter of the statement has no bound value",
};

/* A runtime error in the statement language's own terms (13-parser-binder.md, runtime error table). */
static void run_error_map(struct api_run *run)
{
    const struct lang_frontend *frontend = lang_frontend_find(run->stmt->lang);
    // A file refusal's detail is a CN_DETAIL_* of the API, not an operator's situation.
    if (run->error.code == CN_ERR_FILE_ACCESS_DENIED) return;
    if (run->error.detail == 0 || run->error.detail >= EXEC_DETAIL_COUNT) return;
    if (run->error.message[0] == 0 && detail_text[run->error.detail] != nullptr)
        snprintf(run->error.message, sizeof run->error.message, "%s", detail_text[run->error.detail]);
    if (frontend == nullptr) return;
    const struct lang_error_map *map = lang_error_find(frontend, run->error.detail, run->ctx.error_func);
    if (map == nullptr) return;
    run->error.code = map->code;
    snprintf(run->error.language_code, sizeof run->error.language_code, "%s", map->language_code);
    if (map->message == nullptr) return;
    char text[sizeof run->error.message];
    size_t len = 0;
    for (const char *at = map->message; *at != '\0' && len + 1 < sizeof text; at++) {
        if (at[0] == '%' && at[1] >= '1' && at[1] <= '3') {
            uint32_t arg = (uint32_t)(at[1] - '0');
            uint32_t n = run->error.suggestion_len[arg - 1];
            if (n > sizeof text - 1 - len) n = (uint32_t)(sizeof text - 1 - len);
            memcpy(text + len, run->error.names[arg], n);
            len += n;
            at++;
        } else {
            text[len++] = *at;
        }
    }
    text[len] = '\0';
    memcpy(run->error.message, text, len + 1);
}

/* An error that no table row named takes the language's own code for its class, such as GQL's GQLSTATUS. */
static void run_status_code(struct api_run *run)
{
    const struct lang_frontend *frontend = lang_frontend_find(run->stmt->lang);
    if (frontend == nullptr || frontend->status_code == nullptr || run->error.language_code[0] != 0) return;
    snprintf(run->error.language_code, sizeof run->error.language_code, "%s", frontend->status_code(run->error.code));
}

static cn_status run_param(void *ctx, uint32_t index, val_ref *out)
{
    struct api_run *run = ctx;
    if (index >= run->n_params || API_PARAM(run, index).value == nullptr) {
        cn_status status = exec_error(&run->ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_PARAMETER_MISSING, nullptr, 0);
        // The statement cannot be compiled without the value, as openCypher's ParameterMissing says.
        run->error.phase = CN_PHASE_COMPILE;
        // The parameter's name is the offending name. Its first piece holds the 64 bytes kept.
        const struct api_piece *first = index < run->n_params ? API_PARAM(run, index).name.first : nullptr;
        if (first != nullptr) {
            const cn_slice name = {(const uint8_t *)(first + 1), API_PARAM(run, index).name.len < first->len
                                                                     ? API_PARAM(run, index).name.len
                                                                     : first->len};
            base_error_set_diag(&run->error, CN_DIAG_UNKNOWN_NAME, name);
            snprintf(run->error.message, sizeof run->error.message, "the parameter $%.*s has no bound value",
                     (int)run->error.name_len, run->error.names[0]);
        }
        return status;
    }
    struct api_param *param = &API_PARAM(run, index);
    if (param->n_literals != 0 && !param->literals_done && run->ctx.stmt != nullptr)
        CN_TRY(api_literals_apply(run, param));
    base_cursor cur = {param->value, param->value + param->value_len};
    return api_writer_decode(&run->ctx.run, &cur, out);
}

/* Host thread: the handoff slab is filled from the host source being read, with *len 0 at its end, or given to the host
 * sink being written, or that sink is finished. */
static cn_status run_host_provide(void *ctx, uint8_t *slab, uint32_t *len)
{
    struct api_run *run = ctx;
    if (run->handoff.direction == SCH_HANDOFF_TO_HOST) {
        struct api_host_sink *at = &run->sink[run->sink_at];
        const cn_sink *sink = &API_PARAM(run, at->index).host.sink;
        if (at->finishing) at->finished = true;
        at->failed = at->finishing ? sink->finish(sink->ctx, at->commit ? 1 : 0) : sink->write(sink->ctx, slab, *len);
        return at->failed;
    }
    const struct api_param *param = &API_PARAM(run, run->host.index);
    run->host.failed = param->host_kind == API_HOST_ARROW
                           ? api_arrow_in_read(run, run->host.index, slab, MEM_SLAB_BYTES, len)
                           : param->host.source.read(param->host.source.ctx, slab, MEM_SLAB_BYTES, len);
    return run->host.failed;
}

/* Worker: the bytes of the host source, a slab at a time through the handoff slot. CN_WAIT while the host fills it. */
static cn_status run_host_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct api_run *run = ctx;
    struct api_host_read *host = &run->host;
    *n = 0;
    if (host->pos == host->len) {
        if (host->ended) return CN_EOF;
        if (!host->asked) {
            host->asked = true;
            return sch_handoff(&run->handoff, SCH_HANDOFF_FROM_HOST, run->ctx.wait);
        }
        host->asked = false;
        // A failed host read gives the slab back empty and cancels, because it must not be taken for the end of the
        // source.
        if (run->host.failed != CN_OK)
            return base_error_set(&run->error, run->host.failed, 0, "a host source's read failed");
        if (sch_cancelled(run->owner)) return CN_ERR_CANCELLED;
        host->pos = 0;
        host->len = run->handoff.len;
        if (host->len == 0) {
            host->ended = true;
            return CN_EOF;
        }
    }
    uint32_t take = host->len - host->pos < cap ? host->len - host->pos : cap;
    memcpy(dst, (const uint8_t *)run->handoff.slab.ptr + host->pos, take);
    host->pos += take;
    *n = take;
    return CN_OK;
}

/* Worker: hands n bytes, or the finish, to the host sink. Returns CN_WAIT, then the host's answer on the next call. */
static cn_status run_sink_hand(struct api_host_sink *sink, const uint8_t *src, uint32_t n, bool finishing, bool commit)
{
    struct api_run *run = sink->run;
    if (!sink->asked) {
        if (!finishing && n == 0) return CN_OK;
        if (n > MEM_SLAB_BYTES) return CN_ERR_INTERNAL;
        if (n > 0) memcpy(run->handoff.slab.ptr, src, n);
        run->handoff.len = n;
        sink->finishing = finishing;
        sink->commit = commit;
        sink->asked = true;
        run->sink_at = (uint8_t)(sink - run->sink);
        return sch_handoff(&run->handoff, SCH_HANDOFF_TO_HOST, run->ctx.wait);
    }
    sink->asked = false;
    if (sink->failed != CN_OK)
        return base_error_set(&run->error, sink->failed, 0,
                              finishing ? "a host sink's finish failed" : "a host sink's write failed");
    return sch_cancelled(run->owner) ? CN_ERR_CANCELLED : CN_OK;
}

static cn_status run_sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    return run_sink_hand(ctx, src, n, false, false);
}

static cn_status run_sink_finish(void *ctx, bool commit)
{
    return run_sink_hand(ctx, nullptr, 0, true, commit);
}

/* Worker: parameter index as a sink, when cn_bind_sink bound it. Up to two sinks are written per statement, each
 * once. */
static cn_status run_host_sink(void *ctx, uint32_t index, struct io_sink *out)
{
    struct api_run *run = ctx;
    const uint8_t kind = index < run->n_params ? API_PARAM(run, index).host_kind : API_HOST_NONE;
    if (kind != API_HOST_SINK) return CN_ERR_ARGUMENT;
    if (run->handoff.slab.ptr == nullptr || run->sink[1].started ||
        (run->sink[0].started && run->sink[0].index == index))
        return CN_ERR_INTERNAL;
    struct api_host_sink *sink = &run->sink[run->sink[0].started ? 1 : 0];
    *sink = (struct api_host_sink){.run = run, .index = index, .started = true};
    *out = (struct io_sink){.write = run_sink_write, .finish = run_sink_finish, .ctx = sink};
    return CN_OK;
}

/* Host thread: a sink the statement took and did not finish discards what it received. */
static void run_sink_abandon(struct api_run *run)
{
    for (uint32_t i = 0; i < 2; i++) {
        if (!run->sink[i].started || run->sink[i].finished) continue;
        run->sink[i].finished = true;
        const cn_sink *sink = &API_PARAM(run, run->sink[i].index).host.sink;
        (void)sink->finish(sink->ctx, 0);
    }
}

/* Worker: parameter index as a source, when cn_bind_source bound it. One is read at a time. */
static cn_status run_host_source(void *ctx, uint32_t index, struct io_source *out)
{
    struct api_run *run = ctx;
    const uint8_t kind = index < run->n_params ? API_PARAM(run, index).host_kind : API_HOST_NONE;
    if (kind != API_HOST_SOURCE && kind != API_HOST_ARROW) return CN_ERR_ARGUMENT;
    if (run->handoff.slab.ptr == nullptr) return CN_ERR_INTERNAL;
    run->host = (struct api_host_read){.index = index};
    *out = (struct io_source){
        .read = run_host_read, .ctx = run, .ordinal = index, .format = kind == API_HOST_ARROW ? IO_FMT_ARROW_C : 0};
    return CN_OK;
}

static void slab_drop(struct api_run *run, mem_slab *slab)
{
    if (slab->ptr == nullptr) return;
    exec_batch_unref(run->ctx.lobs, slab->ptr);
    mem_slab_put(run->runtime->mem, run->account, *slab);
    slab->ptr = nullptr;
}

static void lists_lock(struct api_run *run)
{
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&run->released_lock, &idle, 1, memory_order_acquire,
                                                  memory_order_relaxed))
        idle = 0;
}

static void lists_unlock(struct api_run *run)
{
    atomic_store_explicit(&run->released_lock, 0, memory_order_release);
}

/* Gives back the slabs of the batches the host released. Worker, holding busy. */
static void run_drain(struct api_run *run)
{
    lists_lock(run);
    struct api_batch *list = run->released;
    run->released = nullptr;
    run->n_released = 0;
    lists_unlock(run);
    while (list != nullptr) {
        struct api_batch *batch = list;
        list = batch->next;
        slab_drop(run, &batch->slab);
        api_texts_free(&batch->vc.texts, true);
        batch->next = run->free_batches;
        run->free_batches = batch;
        run->outstanding--;
        atomic_fetch_sub_explicit(&run->runtime->result_slabs, 1, memory_order_relaxed);
    }
}

/* Ends the statement in its transaction and gives back everything but the large-value table, which released and
 * outstanding batches still count in. Worker. Idempotent. */
/* STMT_END, once per execution: at its end, its failure or its close, whichever comes first. Its execution id is the
 * address of the statement's error record, which every run_ctx of the statement carries, so a SPILL names the same
 * execution. */
static void run_event_end(struct api_run *run, cn_status status)
{
    if (run->end_emitted || run->phase < PH_START) return;
    run->end_emitted = true;
    const uint64_t now = os_now_monotonic_ns();
    struct base_event event = {
        .version = 1,
        .kind = CN_EVENT_STMT_END,
        .outcome = (uint16_t)status,
        .exec_id = (uint64_t)(uintptr_t)&run->error,
        .time_ns = now,
        .counters = {run->summary.rows, atomic_load_explicit(&run->obs.n[BASE_OBS_PAGES_READ], memory_order_relaxed),
                     atomic_load_explicit(&run->obs.n[BASE_OBS_TEMP_WRITTEN], memory_order_relaxed),
                     (now - run->start_ns) / 1000, (uint64_t)run->grant * MEM_SLAB_BYTES}};
    base_event_emit(run->ctx.run.events, &event);
}

static void run_finish(struct api_run *run, cn_status status)
{
    run_event_end(run, status);
    if (run->exec_open) exec_stmt_close(&run->exec);
    run->exec_open = false;
    if (run->compile_open) lang_compile_close(run->compile);
    run->compile_open = false;
    if (run->opt_open) opt_close(&run->opt);
    run->opt_open = false;
    if (run->stmt_begun) (void)txn_stmt_end(run->txn, status);
    run->stmt_begun = false;
    if (run->own_txn && run->txn != nullptr) {
        if (!run->read_only) job_after_commit(&run->engine->alg, run->txn, false);
        if (run->txn != run->view) txn_rollback(run->txn);
        run->txn = nullptr;
    }
    slab_drop(run, &run->ready);
    for (uint32_t i = run->held_at; i < run->n_held; i++) slab_drop(run, &run->held[i]);
    run->n_held = run->held_at = 0;
    if (run->spool_open) exec_spool_close(&run->spool);
    run->spool_open = false;
    if (run->arena_open) plan_arena_close(&run->arena);
    run->arena_open = false;
    run->finished = true;
}

static uint64_t phase_us(struct api_run *run)
{
    uint64_t now = os_now_monotonic_ns();
    uint64_t us = (now - run->phase_start_ns) / 1000;
    run->phase_start_ns = now;
    return us;
}

/* A parameter or column name of any length, copied in pieces into chunk. A long name is the compile's temp large value,
 * which this execution gives back. */
static cn_status run_name(struct api_run *run, plan_ref ref, mem_chunk *chunk, struct api_pieces *out)
{
    void *pinned = nullptr;
    *out = (struct api_pieces){0};
    if (ref == 0) return CN_OK;
    CN_TRY(plan_arena_pin(&run->arena, ref, &pinned));
    const struct plan_name name = *(const struct plan_name *)pinned;
    plan_arena_unpin(&run->arena, ref);
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    struct val_reader reader;
    struct base_src src;
    if (name.is_lob) {
        CN_TRY(plan_arena_pin(&run->arena, name.bytes, &pinned));
        memcpy(value.u.raw, pinned, sizeof(lob_loc));
        plan_arena_unpin(&run->arena, name.bytes);
        CN_TRY(val_src_open(&src, &reader, &value, &run->ctx.run));
    }
    for (uint64_t off = 0; off < name.len;) {
        const uint32_t want = name.len - off < API_TEXT_PIECE ? (uint32_t)(name.len - off) : API_TEXT_PIECE;
        uint8_t *room = nullptr;
        CN_TRY(api_pieces_add(run->runtime->mem, chunk, out, want, &room));
        if (!name.is_lob) {
            CN_TRY(plan_arena_pin(&run->arena, name.bytes, &pinned));
            memcpy(room, pinned, want);
            plan_arena_unpin(&run->arena, name.bytes);
        }
        for (uint32_t got = 0, part = 0; name.is_lob && got < want; got += part) {
            CN_TRY(src.read_at(&src, off + got, room + got, want - got, &part));
            if (part == 0) return CN_ERR_INTERNAL;
        }
        off += want;
    }
    return CN_OK;
}

/* After a prepare's compile: puts the parameter names into the statement's own memory. */
static cn_status run_params_learn(struct api_run *run)
{
    struct api_stmt *stmt = run->stmt;
    plan_ref list = lang_compile_params(run->compile);
    uint64_t count = 0;
    CN_TRY(plan_list_count(&run->arena, list, &count));
    CN_TRY(api_table_alloc(run->runtime->mem, &stmt->chunk, count, sizeof(struct api_param), &stmt->params));
    for (uint32_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(&run->arena, list, i, &ref));
        CN_TRY(run_name(run, ref, &stmt->chunk, &API_PARAM(stmt, i).name));
    }
    stmt->n_params = (uint32_t)count;
    return CN_OK;
}

cn_status api_chunk_alloc(mem_runtime *runtime, mem_chunk *chunk, uint32_t bytes, void **out)
{
    if (bytes == 0) bytes = 8;
    cn_status status = mem_chunk_alloc(chunk, bytes, 8, out);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(runtime, chunk->account, 1))
        status = mem_chunk_alloc(chunk, bytes, 8, out);
    if (status != CN_OK) return status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status;
    memset(*out, 0, bytes);
    return CN_OK;
}

cn_status api_table_alloc(mem_runtime *runtime, mem_chunk *chunk, uint64_t n, uint32_t size, struct api_table *out)
{
    *out = (struct api_table){.per_page = MEM_CHUNK_ALLOC_MAX / size, .size = size};
    const uint64_t n_pages = (n + out->per_page - 1) / out->per_page;
    // A page list larger than one allocation would mean billions of records, more than the memory holds anyway.
    if (n > UINT32_MAX || n_pages > MEM_CHUNK_ALLOC_MAX / sizeof(void *)) return CN_ERR_MEMORY_LIMIT;
    CN_TRY(api_chunk_alloc(runtime, chunk, (uint32_t)(n_pages * sizeof(void *)), (void **)&out->pages));
    for (uint64_t page = 0; page < n_pages; page++) {
        const uint64_t left = n - page * out->per_page;
        const uint32_t records = left < out->per_page ? (uint32_t)left : out->per_page;
        CN_TRY(api_chunk_alloc(runtime, chunk, records * size, &out->pages[page]));
    }
    return CN_OK;
}

/* The plan's type of result column i and of its list items, or any when the plan has none. */
static cn_status run_column_type(struct api_run *run, plan_ref columns, uint64_t i, struct api_column *out)
{
    uint64_t count = 0;
    plan_ref ref = 0;
    struct plan_column col;
    struct plan_type element = {.tags = PLAN_TYPE_ANY_TAGS};
    void *pinned = nullptr;
    out->tags = out->element_tags = PLAN_TYPE_ANY_TAGS;
    if (columns == 0) return CN_OK;
    CN_TRY(plan_list_count(&run->arena, columns, &count));
    if (i >= count) return CN_OK;
    CN_TRY(plan_list_get(&run->arena, columns, i, &ref));
    CN_TRY(plan_arena_pin(&run->arena, ref, &pinned));
    col = *(const struct plan_column *)pinned;
    plan_arena_unpin(&run->arena, ref);
    if (col.type.element != 0) {
        CN_TRY(plan_arena_pin(&run->arena, col.type.element, &pinned));
        element = *(const struct plan_type *)pinned;
        plan_arena_unpin(&run->arena, col.type.element);
    }
    out->tags = col.type.tags;
    out->element_tags = element.tags;
    return CN_OK;
}

/* The result's column names, from the Result at the plan's root. */
static cn_status run_columns(struct api_run *run)
{
    struct plan_node *node = nullptr;
    void *pinned = nullptr;
    CN_TRY(plan_node_pin(&run->arena, run->physical, &node));
    uint16_t oper = node->op;
    plan_ref params = node->params, columns = node->columns;
    plan_node_unpin(&run->arena, run->physical);
    if (oper != PLAN_OP_RESULT || params == 0) return CN_OK;
    CN_TRY(plan_arena_pin(&run->arena, params, &pinned));
    struct plan_result result = *(const struct plan_result *)pinned;
    plan_arena_unpin(&run->arena, params);
    uint64_t count = 0, names = 0;
    CN_TRY(plan_list_count(&run->arena, result.columns, &count));
    CN_TRY(plan_list_count(&run->arena, result.names, &names));
    CN_TRY(api_table_alloc(run->runtime->mem, &run->chunk, count, sizeof(struct api_column), &run->cols));
    for (uint32_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        if (i < names) CN_TRY(plan_list_get(&run->arena, result.names, i, &ref));
        CN_TRY(run_name(run, ref, &run->chunk, &API_COL(run, i).name));
        CN_TRY(run_column_type(run, columns, i, &API_COL(run, i)));
    }
    run->n_cols = (uint32_t)count;
    return CN_OK;
}

/* The key of a kept plan: the types of the bound values, and the values themselves when the plan's shape depends on
 * them. */
static uint64_t run_plan_key(const struct api_run *run, bool with_values)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < run->n_params; i++) {
        const struct api_param *param = &API_PARAM(run, i);
        uint32_t len = param->value == nullptr ? 0 : with_values ? param->value_len : 1;
        hash = (hash ^ len) * 0x100000001b3ull;
        for (uint32_t at = 0; at < len; at++) {
            uint8_t byte = param->value[at];
            if (!with_values && byte == FMT_TAG_FALSE) byte = FMT_TAG_TRUE; // one type
            hash = (hash ^ byte) * 0x100000001b3ull;
        }
    }
    return hash;
}

/* Whether a count check of this execution holds for every transaction at its snapshot. It does not once the transaction
 * has written, because its own writes move the counts it reads. */
static bool run_reads_snapshot(const struct api_run *run)
{
    return txn_id(run->txn) == 0;
}

/* Loads the statement's kept plan into the arena when it serves this execution: the catalog version, graph and key must
 * be the same. */
static cn_status run_plan_load(struct api_run *run, bool *loaded)
{
    const struct api_plan *plan = &run->stmt->plan;
    uint64_t catalog_id = 0;
    *loaded = false;
    if (run->op != API_OP_EXECUTE) return CN_OK;
    run->graph = 1;
    cn_status status = store_graph_default(run->txn, &run->graph, &catalog_id);
    if (status != CN_OK && status != CN_ERR_ENTITY_NOT_FOUND) return status;
    // A GQL plan kept on the default graph does not serve a session that has since set another graph.
    if (run->stmt->lang == CN_LANG_GQL &&
        (run->conn->gql_graph.len || run->stmt->gql.session == LANG_SESSION_SET_GRAPH))
        return CN_OK;
    // A transaction that changed the catalog sees a catalog that no version names, so it compiles and keeps nothing.
    if (!plan->valid || txn_catalog_changed(run->txn) || plan->catalog_version != txn_catalog_version(run->txn) ||
        plan->graph != run->graph || plan->key != run_plan_key(run, plan->value_keyed))
        return CN_OK;
    for (uint64_t page = 0; page < plan->image.pages; page++)
        CN_TRY(plan_arena_page_load(&run->arena, plan->pages[page]));
    plan_arena_image_set(&run->arena, &plan->image);
    run->logical = plan->logical;
    run->physical = plan->physical;
    // The counts are those of the last check when the snapshot is the same and this transaction has written nothing.
    bool same = plan->fresh_known && run_reads_snapshot(run) && plan->fresh_snapshot == txn_snapshot(run->txn);
    // A writing transaction moves the counts it reads, and reading them walks every version it wrote. Its checks
    // therefore run only at its 1st, 2nd, 4th, 8th ... execution of the statement. A plan with stale counts is slower,
    // never wrong.
    struct api_plan *kept = &run->stmt->plan;
    if (!same && kept->fresh_left > 0 && kept->fresh_txn == txn_id(run->txn)) {
        kept->fresh_left--;
        same = true;
    }
    run->fresh_pos = same ? UINT64_MAX : 0;
    *loaded = true;
    return CN_OK;
}

/* Statement memory for the kept plan. The statement's grant grows by the slab a full chunk needs. */
static void *stmt_alloc(struct api_run *run, uint32_t bytes)
{
    struct api_stmt *stmt = run->stmt;
    void *out = nullptr;
    cn_status status = mem_chunk_alloc(&stmt->chunk, bytes, 8, &out);
    if (status == CN_ERR_NO_GRANT && mem_grant_grow(run->runtime->mem, stmt->account, 1))
        status = mem_chunk_alloc(&stmt->chunk, bytes, 8, &out);
    return status == CN_OK ? out : nullptr;
}

/* Keeps the plan just made for the statement's next executions, when it fits the statement's memory. A literal above
 * 1,000 bytes lives in this execution's large-value table, which the next one does not have, so such a plan is compiled
 * each time. */
static void run_plan_keep(struct api_run *run, bool read_only)
{
    struct api_plan *plan = &run->stmt->plan;
    struct plan_arena_image image;
    struct plan_sem sem;
    plan->valid = false;
    plan_arena_image_get(&run->arena, &image);
    if (exec_lobs_live(run->ctx.lobs) != 0 || image.pages > MEM_CHUNK_ALLOC_MAX / sizeof(uint8_t *) ||
        txn_catalog_changed(run->txn))
        return;
    if (image.pages > plan->cap_pages) {
        uint8_t **pages = stmt_alloc(run, (uint32_t)(image.pages * sizeof(uint8_t *)));
        if (pages == nullptr) return;
        if (plan->cap_pages != 0) memcpy(pages, plan->pages, plan->cap_pages * sizeof(uint8_t *));
        plan->pages = pages;
        while (plan->cap_pages < image.pages) {
            pages[plan->cap_pages] = stmt_alloc(run, PLAN_IMAGE_PAGE);
            if (pages[plan->cap_pages] == nullptr) return;
            plan->cap_pages++;
        }
    }
    cn_status status = plan_sem_get(&run->arena, &sem);
    for (uint64_t page = 0; page < image.pages && status == CN_OK; page++)
        status = plan_arena_page_save(&run->arena, page, plan->pages[page]);
    if (status != CN_OK) {
        base_error_set(&run->error, CN_OK, 0, nullptr); // the statement runs; only the copy was lost
        return;
    }
    *plan = (struct api_plan){.pages = plan->pages,
                              .cap_pages = plan->cap_pages,
                              .image = image,
                              .logical = run->logical,
                              .physical = run->physical,
                              .catalog_version = txn_catalog_version(run->txn),
                              .graph = run->graph,
                              .key = run_plan_key(run, sem.value_keyed != 0),
                              .fresh_snapshot = txn_snapshot(run->txn),
                              .fresh_txn = txn_id(run->txn),
                              .fresh_gap = 1,
                              .fresh_known = run_reads_snapshot(run),
                              .valid = true,
                              .value_keyed = sem.value_keyed != 0,
                              .read_only = read_only};
}

/* The temp large values of the parameters belong to the statement, so the run's table never counts them. */
static cn_status run_params_foreign(struct api_run *run)
{
    for (uint32_t i = 0; i < run->n_params; i++) {
        if (API_PARAM(run, i).value == nullptr) continue;
        base_cursor cur = {API_PARAM(run, i).value, API_PARAM(run, i).value + API_PARAM(run, i).value_len};
        val_ref value = {0};
        if (!val_decode(&cur, &value)) return CN_ERR_INTERNAL;
        if (value.tag == FMT_TAG_LOB_REF)
            CN_TRY(api_lob_foreign(run->stmt, run->ctx.lobs, (const struct fmt_lob *)(const void *)value.u.raw));
    }
    return CN_OK;
}

static cn_status phase_open(struct api_run *run)
{
    bool kept = false;
    CN_TRY(plan_arena_open(&run->arena, &run->ctx.run));
    run->arena_open = true;
    if (run->ctx.lobs == nullptr) CN_TRY(exec_lobs_open(&run->ctx.lobs, &run->ctx.run));
    CN_TRY(run_params_foreign(run));
    CN_TRY(run_plan_load(run, &kept));
    if (kept) {
        run->phase = PH_FRESH;
        return CN_OK;
    }
    void *compile = nullptr;
    if (run->compile == nullptr) {
        CN_TRY(mem_chunk_alloc(&run->chunk, sizeof(struct lang_compile), 16, &compile));
        run->compile = compile;
    }
    struct base_src text = {.len = run->stmt->text_len, .read_at = text_read, .ctx = run->stmt->pieces};
    struct tmp_stream *tail = &run->stmt->tail;
    if (tail->ctx.temp) {
        tail->ctx.error = &run->error;
        tail->ctx.account = run->account;
        text.read_at = spilled_read;
        text.ctx = run->stmt;
    }
    if (run->op == API_OP_PREPARE) run->ctx.param = nullptr; // a prepare has no values: front ends that need them defer
    CN_TRY(lang_compile_open(run->compile, &run->ctx, run->stmt->lang, &text,
                             run->op == API_OP_EXECUTE ? &run->types : nullptr));
    run->compile->gql_graph = (struct base_src){run->conn->gql_graph.len, text_read, run->conn->gql_graph.pieces};
    run->compile->graphql_operation =
        (struct base_src){run->stmt->operation.len, text_read, run->stmt->operation.pieces};
    run->compile_open = true;
    run->phase = PH_LANG;
    return CN_OK;
}

/* PROFILE's first run: it runs to its end with its rows dropped, and the next run returns the profile rows. */
static bool run_profiling(const struct api_run *run)
{
    return (run->stmt->flags & CN_PROFILE) != 0 && !run->profiled;
}

/* Whether the transaction takes the plan. A write under a read-only autocommit transaction is run again in a read-write
 * one. */
static cn_status run_access(struct api_run *run, bool read_only)
{
    if (!read_only && run->engine->read_only)
        return base_error_set(&run->error, CN_ERR_NOT_ALLOWED, 0, "the database is open read-only");
    // A prepare without the values cannot always tell that a statement writes: these two promises are kept here.
    if (!read_only && run->stmt->from_template)
        return base_error_set(&run->error, CN_ERR_NOT_ALLOWED, 0, "a template must be read-only");
    if (!read_only && (atomic_load_explicit(&run->conn->restrict_mode, memory_order_acquire) & CN_CONN_READ_ONLY) != 0)
        return base_error_set(&run->error, CN_ERR_NOT_ALLOWED, 0, "this connection runs read-only statements only");
    if (!read_only && run->read_only) {
        // The access the prepare proved is less than this compile needs: the host begins a read-write transaction and
        // runs again.
        if (!run->own_txn)
            return base_error_set(&run->error, CN_ERR_NOT_ALLOWED, 0, "a write in a read-only transaction");
        run->retry_writes = true;
        return CN_ERR_NOT_ALLOWED;
    }
    run->streaming = run->own_txn && read_only && !run_profiling(run);
    run->plan_read_only = read_only;
    run->ctx.read_only = read_only;
    run->ctx.adj_cache = nullptr;
    if (read_only && run->read_only) {
        run->ctx.adj_cache = &run->engine->adjacency;
        run->ctx.adj_snapshot = txn_snapshot(run->txn);
        run->ctx.adj_fold = atomic_load(txn_env(run->txn)->fold_gen);
    }
    return CN_OK;
}

/* A name of len bytes that fill gives, held in an account of its own until api_graph_clear, also after an error. */
static cn_status name_save(struct api_runtime *runtime, uint32_t busy_timeout_ms, uint64_t len, api_text_fill_fn *fill,
                           void *ctx, struct api_graph_name *name)
{
    if (len > (uint64_t)MEM_CHUNK_ALLOC_MAX / sizeof *name->pieces * API_TEXT_PIECE) return CN_ERR_MEMORY_LIMIT;
    name->len = len;
    const uint32_t count = (uint32_t)((len + API_TEXT_PIECE - 1) / API_TEXT_PIECE);
    mem_account account;
    CN_TRY(api_account_open(runtime, busy_timeout_ms, nullptr, 1, count + 1, &account));
    mem_runtime *mem = runtime->mem;
    cn_status status = mem_chunk_init(mem, account, &name->chunk);
    if (status != CN_OK) {
        mem_account_close(mem, account);
        return status;
    }
    void *ptr;
    CN_TRY(api_chunk_alloc(mem, &name->chunk, (uint32_t)(count * sizeof *name->pieces), &ptr));
    name->pieces = ptr;
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t off = (uint64_t)i * API_TEXT_PIECE;
        const uint32_t part = len - off < API_TEXT_PIECE ? (uint32_t)(len - off) : API_TEXT_PIECE;
        CN_TRY(api_chunk_alloc(mem, &name->chunk, part, &ptr));
        CN_TRY(fill(ctx, off, ptr, part));
        name->pieces[i] = ptr;
    }
    return CN_OK;
}

static cn_status gql_name_fill(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n)
{
    struct lang_compile *compile = ctx;
    uint32_t got = 0;
    CN_TRY(lang_token_text_at(lang_compile_scanner(compile), &compile->gql_set, offset, dst, n, &got));
    return got == n ? CN_OK : CN_ERR_INTERNAL;
}

static cn_status phase_lang(struct api_run *run, bool *done)
{
    bool compiled = false;
    cn_status status = lang_compile_step(run->compile, &compiled);
    plan_arena_unpin_all(&run->arena);
    CN_TRY(status);
    if (!compiled) return CN_OK;
    run->logical = lang_compile_result(run->compile);
    if (run->stmt->lang == CN_LANG_GQL) { // the program's commands, and the graph it named
        struct plan_sem sem;
        CN_TRY(plan_sem_get(&run->arena, &sem));
        memcpy(&run->stmt->gql, sem.pad, sizeof run->stmt->gql);
        if (run->op == API_OP_EXECUTE) {
            run->graph = run->stmt->gql.graph;
            if (run->stmt->gql.session == LANG_SESSION_SET_GRAPH) {
                uint64_t len = 0;
                CN_TRY(lang_token_text(lang_compile_scanner(run->compile), &run->compile->gql_set, nullptr, 0, &len));
                CN_TRY(name_save(run->runtime, run->engine->busy_timeout_ms, len, gql_name_fill, run->compile,
                                 &run->gql_set));
            }
        }
    }
    // EXPLAIN only the rows describing the plan.
    bool read_only =
        run->logical == 0 || plan_readonly(&run->arena, run->logical) || (run->stmt->flags & CN_EXPLAIN) != 0;
    if (run->op == API_OP_PREPARE) {
        run->stmt->read_only = read_only;
        CN_TRY(run_params_learn(run));
        *done = true;
        return CN_OK;
    }
    lang_compile_close(run->compile);
    run->compile_open = false;
    run->stmt->compiles++;
    if (run->logical == 0) return base_error_set(&run->error, CN_ERR_UNSUPPORTED, 0, "the statement has no plan");
    CN_TRY(run_access(run, read_only));
    struct opt_env env = {.txn = run->txn,
                          .run = &run->ctx.run,
                          .graph = run->graph,
                          .costs = &run_costs,
                          .flags = atomic_load_explicit(&run->engine->opt_flags, memory_order_relaxed),
                          .funcs = run->ctx.funcs};
    CN_TRY(opt_open(&run->opt, &run->arena, run->logical, &env));
    run->opt_open = true;
    run->phase = PH_OPT;
    return CN_OK;
}

/* EXPLAIN: the rows of plan_explain over the plan the statement would run, under a Result over Values, then the stage
 * of each operator at the grant of the first row. PROFILE adds the actual figures of each operator of the root frame
 * after the shared columns. Both end with the detail a procedure gives of how it runs. */
enum : uint32_t {
    EXPLAIN_COLS = 8,
    EXPLAIN_STAGE_COLS = 2,
    EXPLAIN_ACTUAL_COLS = 8,
    EXPLAIN_CELLS = EXPLAIN_COLS + EXPLAIN_ACTUAL_COLS
};

static uint32_t explain_cols(const struct pc_array *stats)
{
    return (stats == nullptr ? EXPLAIN_COLS + EXPLAIN_STAGE_COLS : EXPLAIN_CELLS) + 1;
}

struct explain_build {
    struct api_run *run;
    plan_ref rows;
    uint32_t n_rows;
    struct pc_array *stats; /* struct exec_op_stats; nullptr for EXPLAIN */
    uint64_t n_stats;
    uint64_t grant_bytes; /* EXPLAIN: the grant of the dry run */
};

struct const_sink {
    struct val_sink base;
    uint8_t buf[512];
    uint32_t len;
};

static cn_status const_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct const_sink *out = (struct const_sink *)sink;
    if (n > sizeof out->buf - out->len) return CN_ERR_INTERNAL;
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static cn_status run_object(struct api_run *run, const void *bytes, uint32_t n, plan_ref *out)
{
    void *pinned = nullptr;
    CN_TRY(plan_arena_alloc(&run->arena, n, out));
    CN_TRY(plan_arena_pin(&run->arena, *out, &pinned));
    memcpy(pinned, bytes, n);
    plan_arena_unpin(&run->arena, *out);
    return CN_OK;
}

/* The counts of the row's plan node, from the root frame or summed over the runs of a sub-plan frame. An operator that
 * never ran, or an Eager cut, has none. */
static cn_status explain_actual(const struct explain_build *build, const struct plan_explain_row *row,
                                struct exec_op_stats *out, bool *found)
{
    *found = false;
    for (uint64_t k = 0; build->stats != nullptr && k < build->n_stats && !*found; k++) {
        CN_TRY(pc_array_get(build->stats, k, out));
        *found = out->node == row->node;
    }
    return CN_OK;
}

static val_ref actual_cell(const struct exec_op_stats *actual, uint64_t value)
{
    return actual == nullptr ? (val_ref){.tag = FMT_TAG_NULL}
                             : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)value};
}

static cn_status explain_row(void *ctx, const struct plan_explain_row *row)
{
    struct explain_build *build = ctx;
    const val_ref none = {.tag = FMT_TAG_NULL};
    struct exec_op_stats counts = {0};
    bool found = false;
    CN_TRY(explain_actual(build, row, &counts, &found));
    const struct exec_op_stats *actual = found ? &counts : nullptr;
    const struct exec_op_stats *a = &counts;
    char detail[256];
    uint32_t detail_len = 0;
    CN_TRY(exec_proc_explain(&build->run->ctx, row->node, detail, sizeof detail, &detail_len));
    val_ref cells[EXPLAIN_CELLS + 1] = {
        {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row->id},
        row->parent == UINT64_MAX ? none : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row->parent},
        {.tag = FMT_TAG_STRING, .u.s = row->op_name},
        {.tag = FMT_TAG_FLOAT, .u.f = row->card.est},
        {.tag = FMT_TAG_FLOAT, .u.f = row->pages},
        {.tag = FMT_TAG_FLOAT, .u.f = row->temp_bytes},
        {.tag = FMT_TAG_INTEGER, .u.i = row->min_slabs},
        row->eager_text.len == 0 ? none : (val_ref){.tag = FMT_TAG_STRING, .u.s = row->eager_text},
        actual_cell(actual, a->rows_in),
        actual_cell(actual, a->rows_out),
        actual_cell(actual, a->turns),
        actual_cell(actual, a->cpu_ns),
        actual_cell(actual, a->io_wait_ns),
        actual_cell(actual, a->temp_written),
        actual_cell(actual, a->temp_read),
        actual_cell(actual, a->stage),
    };
    if (build->stats == nullptr) {
        cells[EXPLAIN_COLS] =
            row->stage == UINT32_MAX ? none : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row->stage};
        cells[EXPLAIN_COLS + 1] =
            build->n_rows != 0 ? none : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)build->grant_bytes};
    }
    const uint32_t n_cols = explain_cols(build->stats);
    cells[n_cols - 1] =
        detail_len == 0 ? none : (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)detail, detail_len}};
    plan_ref list = 0;
    for (uint32_t i = 0; i < n_cols; i++) {
        struct const_sink sink = {{const_write}, {0}, 0};
        struct plan_expr expr = {.kind = PLAN_EXPR_CONST};
        plan_ref cell = 0;
        CN_TRY(val_encode(&cells[i], &sink.base));
        CN_TRY(run_object(build->run, sink.buf, sink.len, &expr.arg));
        expr.aux = sink.len;
        CN_TRY(run_object(build->run, &expr, sizeof expr, &cell));
        CN_TRY(plan_list_append(&build->run->arena, &list, cell));
    }
    CN_TRY(plan_list_append(&build->run->arena, &build->rows, list));
    build->n_rows++;
    return CN_OK;
}

static cn_status explain_node(struct api_run *run, uint16_t op, plan_ref child, const void *params, uint32_t bytes,
                              plan_ref cols, plan_ref *out)
{
    struct plan_node *pinned = nullptr;
    plan_ref ref = 0;
    CN_TRY(run_object(run, params, bytes, &ref));
    CN_TRY(plan_node_new(&run->arena, op, out));
    if (child != 0) CN_TRY(plan_node_child_add(&run->arena, *out, child));
    CN_TRY(plan_node_pin(&run->arena, *out, &pinned));
    pinned->params = ref;
    pinned->columns = cols;
    plan_node_unpin(&run->arena, *out);
    return CN_OK;
}

/* The kept plan stays the statement's own. Only this execution runs the rows. */
static cn_status run_explain(struct api_run *run, struct pc_array *stats, uint64_t n_stats)
{
    static const char *const names[EXPLAIN_CELLS] = {
        "id",      "parent",   "operator", "rows",   "pages",      "temp_bytes",   "min_slabs", "eager",
        "rows_in", "rows_out", "turns",    "cpu_ns", "io_wait_ns", "temp_written", "temp_read", "stage"};
    static const uint8_t tags[EXPLAIN_CELLS] = {FMT_TAG_INTEGER, FMT_TAG_INTEGER, FMT_TAG_STRING,  FMT_TAG_FLOAT,
                                                FMT_TAG_FLOAT,   FMT_TAG_FLOAT,   FMT_TAG_INTEGER, FMT_TAG_STRING,
                                                FMT_TAG_INTEGER, FMT_TAG_INTEGER, FMT_TAG_INTEGER, FMT_TAG_INTEGER,
                                                FMT_TAG_INTEGER, FMT_TAG_INTEGER, FMT_TAG_INTEGER, FMT_TAG_INTEGER};
    static const char *const stage_names[EXPLAIN_STAGE_COLS] = {"stage", "grant_bytes"};
    struct explain_build build = {.run = run, .stats = stats, .n_stats = n_stats};
    plan_ref stages = 0;
    if (stats == nullptr) {
        // The grant of the dry run: the statement's option, else what an admission would give now.
        uint32_t slabs = run->stmt->explain_grant_slabs;
        if (slabs == 0) slabs = run_want(run->runtime->mem);
        if (slabs < MEM_STATEMENT_MIN_SLABS) slabs = MEM_STATEMENT_MIN_SLABS;
        build.grant_bytes = (uint64_t)slabs * MEM_SLAB_BYTES;
        CN_TRY(exec_stage_plan(&run->arena, run->ctx.funcs, run->physical, slabs, &stages));
    }
    CN_TRY(plan_explain(&run->arena, run->physical, stages, explain_row, &build));
    const uint32_t n_cols = explain_cols(stats);
    struct plan_values values = {.n_rows = build.n_rows, .n_cols = n_cols, .rows = build.rows};
    struct plan_result result = {0};
    plan_ref cols = 0, node = 0;
    for (uint32_t i = 0; i < n_cols; i++) {
        const bool detail = i + 1 == n_cols, staged = !detail && stats == nullptr && i >= EXPLAIN_COLS;
        const char *text = detail ? "detail" : staged ? stage_names[i - EXPLAIN_COLS] : names[i];
        const uint8_t tag = detail ? FMT_TAG_STRING : staged ? FMT_TAG_INTEGER : tags[i];
        struct plan_column col = {.type = {.tags = 1u << tag | 1u << FMT_TAG_NULL, .flags = PLAN_TYPE_NULLABLE},
                                  .kind = PLAN_COL_VALUE};
        struct plan_name name = {.len = strlen(text)};
        plan_ref ref = 0;
        CN_TRY(run_object(run, text, (uint32_t)name.len, &name.bytes));
        CN_TRY(run_object(run, &name, sizeof name, &col.name));
        CN_TRY(run_object(run, &col, sizeof col, &ref));
        CN_TRY(plan_list_append(&run->arena, &cols, ref));
        CN_TRY(plan_list_append(&run->arena, &result.columns, i));
        CN_TRY(plan_list_append(&run->arena, &result.names, col.name));
    }
    CN_TRY(explain_node(run, PLAN_OP_VALUES, 0, &values, sizeof values, cols, &node));
    CN_TRY(explain_node(run, PLAN_OP_RESULT, node, &result, sizeof result, cols, &node));
    run->physical = node;
    return CN_OK;
}

struct profile_stats {
    struct pc_array ops;
    uint64_t n;
};

static cn_status profile_collect(void *ctx, const struct exec_op_stats *row)
{
    struct profile_stats *stats = ctx;
    CN_TRY(pc_array_set(&stats->ops, stats->n, row));
    stats->n++;
    return CN_OK;
}

/* The first run went to its end. Its counts are read before its runner closes, and the plan the next run executes
 * becomes the EXPLAIN rows with those counts. */
static cn_status run_profile(struct api_run *run)
{
    struct profile_stats stats = {0};
    CN_TRY(pc_array_open(&stats.ops, &run->ctx.run, sizeof(struct exec_op_stats), PC_HINT_GROW));
    cn_status status = exec_stmt_profile(&run->exec, profile_collect, &stats);
    if (status != CN_OK) {
        pc_array_close(&stats.ops);
        return status;
    }
    exec_stmt_close(&run->exec);
    run->exec_open = false;
    run->stmt_begun = false;
    status = txn_stmt_end(run->txn, CN_OK);
    if (status == CN_OK) {
        run->summary.execute_us = phase_us(run);
        run->profiled = true;
        status = run_explain(run, &stats.ops, stats.n);
    }
    pc_array_close(&stats.ops);
    CN_TRY(status);
    CN_TRY(run_columns(run));
    run->phase = PH_START;
    return CN_OK;
}

/* Plan in arena: result's columns then execution. */
static cn_status run_planned(struct api_run *run)
{
    if (run->stmt->flags & CN_EXPLAIN) CN_TRY(run_explain(run, nullptr, 0));
    CN_TRY(run_columns(run));
    plan_arena_unpin_all(&run->arena);
    run->summary.compile_us = phase_us(run);
    run->phase = PH_START;
    return CN_OK;
}

static_assert(PLAN_OP_COUNT <= 128, "one bit per operator in api_stmt.ops");

static cn_status op_note(void *ctx, const struct plan_explain_row *row)
{
    uint64_t *ops = ctx;
    if (row->op < 128) ops[row->op / 64] |= UINT64_C(1) << (row->op % 64);
    return CN_OK;
}

static cn_status phase_opt(struct api_run *run)
{
    bool planned = false;
    cn_status status = opt_step(&run->opt, &planned);
    plan_arena_unpin_all(&run->arena);
    CN_TRY(status);
    if (!planned) return CN_OK;
    run->physical = opt_result(&run->opt);
    opt_close(&run->opt);
    run->opt_open = false;
    memset(run->stmt->ops, 0, sizeof run->stmt->ops);
    CN_TRY(plan_explain(&run->arena, run->physical, 0, op_note, run->stmt->ops));
    run_plan_keep(run, run->plan_read_only);
    return run_planned(run);
}

/* A kept plan: reads the counts it was costed with again. When one has moved, or a name it did not know now has an id,
 * the statement is compiled again and the new plan kept. */
static cn_status phase_fresh(struct api_run *run)
{
    bool stale = false;
    run->fresh_checked = run->fresh_checked || run->fresh_pos != UINT64_MAX;
    CN_TRY(opt_fresh_step(&run->arena, run->physical, run->txn, run->graph, &run->fresh_pos, &stale));
    if (stale) {
        run->stmt->plan.valid = false;
        plan_arena_close(&run->arena);
        run->arena_open = false;
        run->phase = PH_OPEN;
        return CN_OK;
    }
    if (run->fresh_pos != UINT64_MAX) return CN_OK;
    struct api_plan *plan = &run->stmt->plan;
    if (run->fresh_checked) {
        plan->fresh_gap = plan->fresh_txn == txn_id(run->txn) && plan->fresh_txn != 0 ? plan->fresh_gap * 2 : 1;
        plan->fresh_left = plan->fresh_gap - 1;
        plan->fresh_txn = txn_id(run->txn);
        plan->fresh_snapshot = txn_snapshot(run->txn);
        plan->fresh_known = run_reads_snapshot(run);
    }
    CN_TRY(run_access(run, run->stmt->plan.read_only));
    return run_planned(run);
}

static cn_status phase_start(struct api_run *run)
{
    uint32_t stmt_seq = 0;
    CN_TRY(txn_stmt_begin(run->txn, !(run->own_txn ? run->read_only : run->plan_read_only), &stmt_seq));
    run->stmt_begun = true;
    CN_TRY(exec_stmt_open(&run->exec, &run->ctx, run->physical, run->grant));
    run->exec_open = true;
    run->phase = PH_EXEC;
    return CN_OK;
}

/* A result batch of a statement whose rows wait for its end: kept in memory while there are few, then in the spool. */
static cn_status run_hold(struct api_run *run, mem_slab slab)
{
    if (!run->spooled && run->n_held < API_HELD_MAX) {
        run->held[run->n_held++] = slab;
        return CN_OK;
    }
    cn_status status = CN_OK;
    if (!run->spool_open) {
        status = exec_spool_open(&run->spool, &run->ctx, TMP_FORWARD);
        run->spool_open = status == CN_OK;
    }
    // The spooled copy keeps the batch's large-value references.
    if (status == CN_OK) status = exec_spool_write(&run->spool, slab.ptr);
    if (status == CN_OK) {
        run->spooled = true;
        mem_slab_put(run->runtime->mem, run->account, slab);
    } else {
        slab_drop(run, &slab);
    }
    return status;
}

/* The statement ran to its end: it leaves its transaction's statement, and an autocommit one commits or ends. */
static cn_status run_end(struct api_run *run, bool *done)
{
    if (run_profiling(run)) return run_profile(run);
    exec_stmt_close(&run->exec);
    run->exec_open = false;
    run->stmt_begun = false;
    CN_TRY(txn_stmt_end(run->txn, CN_OK));
    if (run->spooled) CN_TRY(exec_spool_seal(&run->spool));
    run->summary.execute_us = phase_us(run);
    if (run->own_txn && !run->read_only) {
        run->phase = PH_COMMIT;
        return CN_OK;
    }
    if (run->own_txn) {
        // A read-only transaction ends this way, or stays as the view of its batches until the run is destroyed.
        if (run->txn != run->view) txn_rollback(run->txn);
        run->txn = nullptr;
    }
    run->finished = true;
    run->phase = PH_DELIVER;
    *done = true;
    return run->streaming ? CN_EOF : CN_OK;
}

static cn_status phase_exec(struct api_run *run, bool *done)
{
    cn_status status = exec_stmt_turn(&run->exec);
    if (status == CN_EOF) return run_end(run, done);
    if (status != CN_PENDING) return status;
    mem_slab slab = {0};
    CN_TRY(exec_result_take(&run->exec, &slab));
    if (run_profiling(run)) {
        slab_drop(run, &slab);
        return CN_OK;
    }
    const struct exec_batch *batch = slab.ptr;
    run->summary.rows += batch->rows;
    if (batch->rows == 0) {
        slab_drop(run, &slab);
        return CN_OK;
    }
    if (!run->streaming) return run_hold(run, slab);
    run->ready = slab;
    *done = true;
    return CN_OK;
}

/* COMMIT: the end of a commit, committed or not. Its outcome is the commit's status. */
static void commit_event(struct base_events *events, cn_status status, const struct cn_commit_info *info)
{
    struct base_event event = {.version = 1,
                               .kind = CN_EVENT_COMMIT,
                               .outcome = (uint16_t)status,
                               .exec_id = info->csn,
                               .time_ns = os_now_monotonic_ns(),
                               .counters = {info->log_bytes, info->queue_wait_us, info->sync_us}};
    base_event_emit(events, &event);
}

static cn_status phase_commit(struct api_run *run, bool *done)
{
    cn_status status = ckpt_commit_owned(run->engine->ckpt, run->txn, run->ctx.wait, &run->commit, run->owner);
    if (status == CN_WAIT) return status;
    commit_event(run->engine->events, status, &run->commit);
    job_after_commit(&run->engine->alg, run->txn, status == CN_OK);
    if (status == CN_OK) api_engine_maintain(run->engine);
    struct txn *txn = run->txn;
    run->txn = nullptr;
    run->summary.commit_us = phase_us(run);
    if (status == CN_OK) {
        txn_end(txn);
        run->summary.csn = run->commit.csn;
        run->finished = true;
        run->phase = PH_DELIVER;
        *done = true;
        return CN_OK;
    }
    if (status == CN_COMMIT_UNKNOWN) {
        txn_abandon(txn);
        run->txn_unknown = true;
        return commit_error(&run->error, status, false, run->commit.token);
    }
    txn_rollback(txn);
    return run_error(run, status, CN_PHASE_COMMIT);
}

/* exec_ctx.commit_point: the writes so far commit as those of an autocommit statement would, and the statement goes on
 * in a new transaction of its own. */
static cn_status run_commit_point(void *ctx)
{
    struct api_run *run = ctx;
    if (!run->commit_waiting) {
        CN_TRY(exec_stmt_commit_prepare(&run->exec));
        run->stmt_begun = false;
        CN_TRY(txn_stmt_end(run->txn, CN_OK));
    }
    cn_status status = ckpt_commit_owned(run->engine->ckpt, run->txn, run->ctx.wait, &run->commit, run->owner);
    run->commit_waiting = status == CN_WAIT;
    if (status == CN_WAIT) return status;
    commit_event(run->engine->events, status, &run->commit);
    job_after_commit(&run->engine->alg, run->txn, status == CN_OK);
    struct txn *txn = run->txn;
    run->txn = run->ctx.txn = nullptr;
    if (status == CN_COMMIT_UNKNOWN) {
        txn_abandon(txn);
        run->txn_unknown = true;
        (void)commit_error(&run->error, status, false, run->commit.token);
        return status;
    }
    if (status != CN_OK) {
        txn_rollback(txn);
        return status;
    }
    txn_end(txn);
    api_engine_maintain(run->engine);
    // A gate would park this worker until the drain or the cleaner ran, which may need it: the statement goes on as
    // its transactions already begun do.
    status = api_engine_begin(run->engine, TXN_AUTOCOMMIT | TXN_CONTINUES, nullptr, &run->txn);
    if (status != CN_OK) {
        run->txn = nullptr;
        return base_error_set(&run->error, status, 0, "the statement's next transaction could not begin");
    }
    run->ctx.txn = run->txn;
    uint32_t stmt_seq = 0;
    CN_TRY(txn_stmt_begin(run->txn, true, &stmt_seq));
    run->stmt_begun = true;
    return exec_stmt_commit_resume(&run->exec);
}

/* Puts the next batch for the host into ready. CN_EOF after the last. */
static cn_status run_deliver(struct api_run *run, bool *done)
{
    if (run->ready.ptr == nullptr && run->streaming && !run->finished) return phase_exec(run, done);
    *done = true;
    if (run->ready.ptr != nullptr) return CN_OK;
    if (run->held_at < run->n_held) {
        run->ready = run->held[run->held_at++];
        return CN_OK;
    }
    if (!run->spooled) return CN_EOF;
    mem_slab slab = {0};
    CN_TRY(mem_slab_get(run->runtime->mem, run->account, &slab));
    cn_status status = exec_spool_read(&run->spool, slab.ptr);
    if (status != CN_OK) {
        mem_slab_put(run->runtime->mem, run->account, slab);
        return status;
    }
    run->ready = slab;
    return CN_OK;
}

/* Wraps ready in a batch object for the host. */
static cn_status run_batch_out(struct api_run *run)
{
    if (run->outstanding >= run->credit + run->extra)
        return base_error_set(&run->error, CN_ERR_RESULT_CREDIT, 0, "release earlier batches of this result first");
    struct api_batch *batch = run->free_batches;
    if (batch != nullptr) {
        run->free_batches = batch->next;
    } else {
        void *object = nullptr;
        CN_TRY(mem_chunk_alloc(&run->chunk, sizeof *batch, alignof(struct api_batch), &object));
        batch = object;
    }
    memset(batch, 0, offsetof(struct api_batch, reader));
    batch->vc.run = run;
    batch->slab = run->ready;
    run->ready.ptr = nullptr;
    run->outstanding++;
    atomic_fetch_add_explicit(&run->runtime->result_slabs, 1, memory_order_relaxed);
    lists_lock(run);
    batch->next = nullptr;
    struct api_batch **end = &run->ahead;
    while (*end != nullptr) end = &(*end)->next;
    *end = batch;
    run->n_ahead++;
    lists_unlock(run);
    return CN_OK;
}

/* Whether a request that has a batch for the host makes one more, so that the next requests need no task. It doubles
 * what a request makes, stops once the request has taken AHEAD_NS, and holds more than the credit only in memory nobody
 * else has asked for. */
static bool run_more(struct api_run *run)
{
    enum : uint32_t { AHEAD_MAX = 8, AHEAD_NS = 200000 };
    if (!run->streaming || run->finished || run->n_ahead >= run->ahead_want ||
        os_now_monotonic_ns() - run->request_ns > AHEAD_NS) {
        run->ahead_want = run->ahead_want < AHEAD_MAX ? 2 * run->ahead_want : AHEAD_MAX;
        return false;
    }
    if (run->outstanding < run->credit + run->extra) return true;
    if (!mem_grant_grow(run->runtime->mem, run->account, 1)) return false;
    run->extra++;
    return true;
}

/* The batches of one request. A failure after the first waits for the request that finds no batch left. */
static cn_status run_next(struct api_run *run, bool *done)
{
    for (;;) {
        cn_status status = run->late;
        run->late = CN_OK;
        if (status == CN_OK) status = run_deliver(run, done);
        if (status == CN_OK && *done) status = run_batch_out(run);
        if (run->n_ahead == 0 || status == CN_WAIT) return status;
        if (status != CN_OK && status != CN_EOF) run->late = status;
        *done = status != CN_OK || !run_more(run);
        if (*done) return CN_OK;
    }
}

/* The values of a batch the host holds and the last batches of an ended statement take memory from the grant, and
 * nothing resumes it for them. */
static uint32_t run_keep(const struct api_run *run)
{
    return run->outstanding == 0 && (run->exec_open || run->spool_open) ? 0 : MEM_PARKED_SLABS;
}

/* Between two requests: the operators' memory to temp pages, then the unused grant to whoever waits. A failure is the
 * next request's answer. */
static void run_park(struct api_run *run)
{
    mem_runtime *mem = run->runtime->mem;
    const uint32_t before = mem_grant_of(mem, run->account);
    cn_status status = CN_OK;
    for (bool done = !run->exec_open || run->late != CN_OK; !done && status == CN_OK;)
        status = exec_stmt_park_step(&run->exec, &done);
    if (status != CN_OK && status != CN_ERR_NO_FRAME) run->late = status;
    // Under a shrink request a put takes its slab off the grant: the statement needs that one again too.
    const uint32_t after = mem_grant_of(mem, run->account);
    run->parked += (before > after ? before - after : 0) + mem_grant_park(mem, run->account, run_keep(run));
}

static enum sch_turn_result run_turn_body(void *state, struct sch_wait_desc *wait, cn_status *out);

/* A turn of the statement, to which buf and tmp charge their reads and temp writes. */
static enum sch_turn_result run_turn(void *state, struct sch_wait_desc *wait, cn_status *out)
{
    struct base_obs *outer = base_obs_now;
    base_obs_now = &((struct api_run *)state)->obs;
    enum sch_turn_result result = run_turn_body(state, wait, out);
    base_obs_now = outer;
    // A pin kept past the turn would be given back by whichever worker runs the next one.
    buf_pool *pool = ((struct api_run *)state)->ctx.run.pool;
    CN_ASSERT(pool == nullptr || buf_pins_held(pool) == 0);
    return result;
}

static enum sch_turn_result run_turn_body(void *state, struct sch_wait_desc *wait, cn_status *out)
{
    struct api_run *run = state;
    bool done = false;
    cn_status status = CN_OK;
    run->ctx.wait = wait;
    // A close, a release, and the termination of the result run what was cancelled. A park serves another call: the
    // cancel of that one is not this result's.
    if (run->op >= API_OP_CLOSE)
        atomic_store_explicit(&run->cancelled, 0, memory_order_release);
    else if (run->op != API_OP_PARK && sch_cancelled(run->owner))
        atomic_store_explicit(&run->cancelled, 1, memory_order_release);
    run_drain(run);
    switch (run->op) {
    case API_OP_PREPARE:
    case API_OP_EXECUTE:
        switch (run->phase) {
        case PH_OPEN: status = phase_open(run); break;
        case PH_LANG: status = phase_lang(run, &done); break;
        case PH_OPT: status = phase_opt(run); break;
        case PH_FRESH: status = phase_fresh(run); break;
        case PH_START: status = phase_start(run); break;
        case PH_EXEC: status = phase_exec(run, &done); break;
        case PH_COMMIT: status = phase_commit(run, &done); break;
        default: status = CN_ERR_INTERNAL;
        }
        // A streaming result that ends before its first batch still opens: the first next call returns the end.
        if (run->op == API_OP_EXECUTE && done && status == CN_EOF) status = CN_OK;
        break;
    case API_OP_NEXT:
        status = run_next(run, &done);
        if (status == CN_EOF) run_event_end(run, CN_OK);
        break;
    case API_OP_DESTROY:
        run_finish(run, CN_ERR_CANCELLED);
        run_drain(run);
        if (run->view != nullptr && view_leave(run->runtime, &run->view_link)) txn_rollback(run->view);
        run->view = nullptr;
        if (run->ctx.lobs != nullptr) exec_lobs_close(run->ctx.lobs);
        run->ctx.lobs = nullptr;
        done = true;
        break;
    case API_OP_PARK:
        run_park(run);
        done = true;
        break;
    case API_OP_CLOSE: run_finish(run, CN_ERR_CANCELLED); [[fallthrough]];
    default: done = true;
    }
    // The arena keeps a page fixed after its last unpin, and a fix belongs to the worker that ran this turn.
    if (run->arena_open) plan_arena_unpin_all(&run->arena);
    if (status == CN_WAIT) return SCH_WAIT;
    if (status == CN_OK && !done) return SCH_AGAIN;
    // Only a cancelled run goes on without the grant it gave back (run_unpark).
    if (status == CN_ERR_NO_GRANT && run->op == API_OP_NEXT && run->parked != 0) status = CN_ERR_CANCELLED;
    if (status != CN_OK && status != CN_EOF && !(run->op == API_OP_NEXT && status == CN_ERR_RESULT_CREDIT)) {
        uint32_t phase = run->phase < PH_START     ? CN_PHASE_COMPILE
                         : run->phase == PH_COMMIT ? CN_PHASE_COMMIT
                                                   : CN_PHASE_RUNTIME;
        (void)run_error(run, status, phase);
        // A position is a byte of the statement text; a reader's offset in its source is already in the message.
        if (phase != CN_PHASE_COMPILE) run->error.position = UINT64_MAX;
        if (phase == CN_PHASE_RUNTIME) run_error_map(run);
        run_status_code(run);
        status = run->error.code;
        run_finish(run, status);
    }
    if (run->op == API_OP_PREPARE) run_finish(run, CN_OK);
    *out = status;
    return SCH_DONE;
}

static void run_lock(struct api_run *run)
{
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&run->busy, &idle, 1, memory_order_acquire, memory_order_relaxed)) {
        if (idle != 0) os_park(&run->busy, idle, 10);
        idle = 0;
    }
}

static bool run_try_lock(struct api_run *run)
{
    uint32_t idle = 0;
    return atomic_compare_exchange_strong_explicit(&run->busy, &idle, 1, memory_order_acquire, memory_order_relaxed);
}

static void run_unlock(struct api_run *run)
{
    atomic_store_explicit(&run->busy, 0, memory_order_release);
    os_unpark_all(&run->busy);
}

static uint32_t conn_poll(void *ctx)
{
    const struct api_conn *conn = ctx;
    api_t_callback_depth++;
    uint32_t answer = conn->poll(conn->poll_ctx);
    api_t_callback_depth--;
    return answer;
}

uint64_t api_deadline_ns(uint64_t start_ns, uint64_t timeout_ms)
{
    if (timeout_ms == 0) return 0;
    return timeout_ms >= (UINT64_MAX - start_ns) / 1000000u ? UINT64_MAX : start_ns + timeout_ms * 1000000u;
}

uint32_t api_poll_period(const struct api_conn *conn, uint64_t deadline_ns)
{
    const uint32_t period = conn->poll != nullptr ? conn->interrupt_ms : 50;
    return deadline_ns != 0 && period > 10 ? 10 : period;
}

uint32_t api_poll(struct api_conn *conn, const struct sch_owner *owner, uint64_t deadline_ns, uint64_t *host_poll_ns,
                  _Atomic uint32_t *cancelled)
{
    const uint64_t now = os_now_monotonic_ns();
    uint32_t stop = 0;
    if (deadline_ns != 0 && now >= deadline_ns) {
        stop = API_POLL_TIMEOUT;
    } else if (conn->poll != nullptr && now >= *host_poll_ns) {
        *host_poll_ns = now + (uint64_t)conn->interrupt_ms * 1000000u;
        if (conn_poll(conn) != 0) stop = 1;
    }
    // cn_cancel sets the owner's word, which a turn reads only when it starts.
    if (stop == 0 && sch_cancelled(owner)) stop = 1;
    // The turn in progress reads this word, so one long step (a function building a large value) ends too.
    if (stop != 0) atomic_store_explicit(cancelled, 1, memory_order_release);
    return stop;
}

static uint32_t run_poll(void *ctx)
{
    struct api_run *run = ctx;
    const uint32_t stop = api_poll(run->conn, run->owner, run->deadline_ns, &run->host_poll_ns, &run->cancelled);
    if (stop == API_POLL_TIMEOUT) run->timed_out = true;
    return stop;
}

/* Whether a park could take slabs: a parked result has some again once the host releases its batches. */
static bool run_has_spare(struct api_run *run)
{
    if (run->parked == 0) return true;
    lists_lock(run);
    const bool released = run->released != nullptr;
    lists_unlock(run);
    mem_runtime *mem = run->runtime->mem;
    return released || mem_grant_of(mem, run->account) > mem_used_of(mem, run->account) + run_keep(run);
}

enum park_sweep : uint8_t { SWEEP_GAVE, SWEEP_NOTHING, SWEEP_UNSURE };

/* Parks the first idle result that gives slabs back; SWEEP_NOTHING if no idle result of conn has any left. One sweep at
 * a time. */
static enum park_sweep api_results_park(struct api_runtime *runtime, const struct api_conn *conn)
{
    uint32_t turn = atomic_load_explicit(&runtime->park_turn, memory_order_relaxed);
    if ((turn & 1) != 0 || !atomic_compare_exchange_strong_explicit(&runtime->park_turn, &turn, turn + 1,
                                                                    memory_order_acquire, memory_order_relaxed))
        return SWEEP_UNSURE;
    struct api_run *run = nullptr;
    enum park_sweep sweep = SWEEP_NOTHING;
    for (uint32_t slot = 0; sweep != SWEEP_GAVE && (run = api_acquire_from(runtime, CN_KIND_RESULT, &slot)) != nullptr;
         slot++) {
        if (run_try_lock(run)) {
            if (run_has_spare(run)) {
                struct sch_request request = {.turn = run_turn, .state = run, .owner = run->owner};
                const uint32_t parked = run->parked;
                run->op = API_OP_PARK;
                if (sch_request_run(runtime->sch, &request, 0, nullptr, nullptr) != CN_OK)
                    sweep = SWEEP_UNSURE;
                else if (run->parked != parked)
                    sweep = SWEEP_GAVE;
            }
            run_unlock(run);
        } else if (run->conn == conn) {
            sweep = SWEEP_UNSURE;
        }
        api_release(runtime, slot);
    }
    atomic_store_explicit(&runtime->park_turn, turn + 2, memory_order_release);
    os_unpark_all(&runtime->park_turn);
    return sweep;
}

bool api_admission_wait(struct api_runtime *runtime, const struct api_conn *conn, const struct mem_admission *queue,
                        uint64_t since_ns)
{
    enum : uint64_t { ADMIT_PARK_NS = 10000000 };
    enum park_sweep sweep = SWEEP_UNSURE;
    if (os_now_monotonic_ns() - since_ns >= ADMIT_PARK_NS) sweep = api_results_park(runtime, conn);
    if (sweep == SWEEP_GAVE) return false;
    os_park(queue->word, queue->value, 10);
    return sweep == SWEEP_NOTHING;
}

static const char *admit_text(cn_status status)
{
    return status == CN_ERR_BUSY ? "other statements hold the memory: read or close their results"
                                 : "no memory grant for the statement";
}

static cn_status run_admit(struct api_runtime *runtime, const struct api_conn *conn, struct base_events *events,
                           uint32_t exact, mem_account *account, uint32_t *grant);

/* Under the run's lock, which the wait gives up: the grant a parked run gave back, admitted as a new statement's is. */
static cn_status run_unpark(struct api_run *run)
{
    mem_runtime *mem = run->runtime->mem;
    while (run->parked != 0 && (run->exec_open || run->spool_open)) {
        const uint32_t missing = run->parked;
        mem_account account = 0;
        uint32_t grant = 0;
        run_unlock(run);
        const cn_status status = run_admit(run->runtime, run->conn, run->engine->events, missing, &account, &grant);
        run_lock(run);
        // A cancelled run answers through its task, which needs none.
        if (status == CN_ERR_CANCELLED) return CN_OK;
        if (status != CN_OK) return base_error_set(&run->error, status, 0, admit_text(status));
        // Another call may have resumed, parked or closed it meanwhile.
        if (run->parked == missing && (run->exec_open || run->spool_open)) {
            mem_grant_join(mem, run->account, account);
            run->parked = 0;
        } else {
            mem_account_close(mem, account);
        }
    }
    return CN_OK;
}

cn_status api_run_resume(struct api_run *run)
{
    run_lock(run);
    return run_unpark(run);
}

void api_run_unlock(struct api_run *run)
{
    run_unlock(run);
}

/* Host thread: runs one operation of the run as a worker task, then gives back the slabs of the batches released
 * meanwhile. */
static cn_status run_task(struct api_run *run, uint8_t op, bool interruptible)
{
    struct api_conn *conn = run->conn;
    struct sch_request request = {.turn = run_turn, .state = run, .owner = run->owner};
    run_lock(run);
    if (op == API_OP_NEXT) {
        const cn_status resumed = run_unpark(run);
        if (resumed != CN_OK) {
            run_unlock(run);
            return resumed;
        }
    }
    // The last request closed the slot. Its slab and the bytes not yet taken stay (0 means the slab is with the
    // worker).
    if (run->handoff.slab.ptr != nullptr) {
        atomic_store_explicit(&run->handoff.word, 0, memory_order_relaxed);
        request.handoff = &run->handoff;
        request.provider = run_host_provide;
        request.provider_ctx = run;
    }
    run->op = op;
    run->request_ns = os_now_monotonic_ns();
    const uint32_t period = api_poll_period(conn, run->deadline_ns);
    cn_status status = interruptible && period != 0
                           ? sch_request_run(run->runtime->sch, &request, period, run_poll, run)
                           : sch_request_run(run->runtime->sch, &request, 0, nullptr, nullptr);
    // Cleanup even if admission was temporarily full.
    while (!interruptible && status == CN_ERR_BUSY && atomic_load(&request.host_word) == 0)
        status = sch_request_run(run->runtime->sch, &request, 0, nullptr, nullptr);
    if (status == CN_ERR_BUSY && atomic_load(&request.host_word) == 0)
        base_error_set(&run->error, status, 0, "no scheduler slot for the statement");
    if (status == CN_ERR_CANCELLED && run->timed_out)
        base_error_set(&run->error, CN_ERR_CANCELLED, 0, "the statement ran past its CN_STMT_TIMEOUT_MS");
    // A failed host read cancels the task, and the statement fails with the host's error.
    if (status != CN_OK && run->host.failed != CN_OK) {
        status = run->host.failed;
        base_error_set(&run->error, status, 0, "a host source's read failed");
    }
    if (status != CN_OK && (run->sink[0].failed != CN_OK || run->sink[1].failed != CN_OK)) {
        status = run->sink[0].failed != CN_OK ? run->sink[0].failed : run->sink[1].failed;
        base_error_set(&run->error, status, 0, "a host sink's write failed");
    }
    if (status != CN_OK && status != CN_EOF && status != CN_PENDING) run_sink_abandon(run);
    run_unlock(run);
    while (atomic_load_explicit(&run->released_lock, memory_order_acquire) == 0 && run->released != nullptr &&
           run_try_lock(run)) {
        run->op = API_OP_DRAIN;
        (void)sch_request_run(run->runtime->sch, &request, 0, nullptr, nullptr);
        run_unlock(run);
    }
    return status;
}

/* GRANT_WAIT: an admission that waited, reported once it is given or refused. */
static void grant_wait_event(struct base_events *events, uint64_t waited_from, uint32_t want, cn_status status)
{
    const uint64_t now = os_now_monotonic_ns();
    const uint64_t asked = (uint64_t)want * MEM_SLAB_BYTES;
    struct base_event event = {.version = 1,
                               .kind = CN_EVENT_GRANT_WAIT,
                               .outcome = (uint16_t)status,
                               .exec_id = waited_from,
                               .time_ns = now,
                               .counters = {(now - waited_from) / 1000, asked, status == CN_OK ? asked : 0}};
    base_event_emit(events, &event);
}

/* A grant for one execution, of exact slabs unless 0; waits in the admission queue on host thread. */
static cn_status run_admit(struct api_runtime *runtime, const struct api_conn *conn, struct base_events *events,
                           uint32_t exact, mem_account *account, uint32_t *grant)
{
    struct mem_admission queue = {0};
    uint64_t waited_from = 0;
    bool swept = false;
    const uint32_t busy_ms = conn_engine(runtime, conn)->busy_timeout_ms;
    uint32_t want = exact != 0 ? exact : run_want(runtime->mem);
    if (exact == 0 && want < API_RUN_WANT) {
        exec_adj_evict(&conn_engine(runtime, conn)->adjacency);
        want = run_want(runtime->mem);
    }
    for (;;) {
        cn_status status = mem_admit(runtime->mem, want, want, exact != 0 ? MEM_ADMIT_RESUME : 0, &queue, account);
        if (status == CN_ERR_MEMORY_LIMIT && exact == 0 && want > MEM_STATEMENT_MIN_SLABS) {
            want = MEM_STATEMENT_MIN_SLABS; // other holders took what the preview saw
            continue;
        }
        *grant = want;
        if (status == CN_OK) mem_account_owner(runtime->mem, *account, conn);
        if (status != CN_WAIT && waited_from != 0) grant_wait_event(events, waited_from, want, status);
        if (status != CN_WAIT) return status;
        if (waited_from == 0) waited_from = os_now_monotonic_ns();
        if (atomic_load_explicit(&conn->cancel, memory_order_acquire) & API_CANCELLED) {
            mem_admit_cancel(runtime->mem, &queue);
            if (waited_from != 0) grant_wait_event(events, waited_from, want, CN_ERR_CANCELLED);
            return CN_ERR_CANCELLED;
        }
        // The thread that waits here is the one that reads or closes the results of its connection.
        const bool blocked = swept && mem_admit_blocked(runtime->mem, &queue, want, conn);
        if (blocked && exact == 0 && want > MEM_STATEMENT_MIN_SLABS) {
            want = MEM_STATEMENT_MIN_SLABS;
            continue;
        }
        // Results the host neither reads nor closes keep the slabs they are parked on, so the wait is bounded.
        if (blocked || (busy_ms != UINT32_MAX && os_now_monotonic_ns() - waited_from >= (uint64_t)busy_ms * 1000000)) {
            mem_admit_cancel(runtime->mem, &queue);
            grant_wait_event(events, waited_from, want, CN_ERR_BUSY);
            return CN_ERR_BUSY;
        }
        swept = api_admission_wait(runtime, conn, &queue, waited_from);
    }
}

static void run_free(struct api_run *run)
{
    struct api_runtime *runtime = run->runtime;
    mem_account account = run->account;
    mem_chunk chunk = run->chunk;
    const bool retired = run->retired;
    if (run->stmt->tail.ctx.temp) {
        struct tmp_stream *tail = &run->stmt->tail;
        struct run_ctx ctx = tail->ctx;
        ctx.error = nullptr;
        uint8_t saved[TMP_SAVED_BYTES];
        tmp_stream_save(tail, saved);
        CN_ASSERT(tmp_stream_load(&ctx, saved, tail) == CN_OK);
    }
    api_graph_clear(runtime, &run->gql_set);
    api_arrow_in_close(run);
    run_sink_abandon(run);
    if (run->owner != nullptr) sch_owner_close(runtime->sch, run->owner);
    sch_handoff_deinit(&run->handoff);
    mem_chunk_deinit(&chunk);
    if (!retired) mem_account_close(runtime->mem, account); // a retired account closed at its last put
}

/* A run of stmt with its account, owner and statement context. No task has run yet. */
static cn_status run_new(struct api_runtime *runtime, struct api_stmt *stmt, struct api_run **out,
                         struct base_error *error)
{
    mem_account account = 0;
    uint32_t grant = 0;
    mem_chunk chunk = {0};
    void *object = nullptr;
    *out = nullptr;
    cn_status status = run_admit(runtime, stmt->conn, stmt->engine->events, 0, &account, &grant);
    if (status != CN_OK) return base_error_set(error, status, 0, admit_text(status));
    status = mem_chunk_init(runtime->mem, account, &chunk);
    if (status == CN_OK) status = mem_chunk_alloc(&chunk, sizeof(struct api_run), 16, &object);
    if (status != CN_OK) {
        if (chunk.first != nullptr) mem_chunk_deinit(&chunk);
        mem_account_close(runtime->mem, account);
        return base_error_set(error, status, 0, "no memory for the statement");
    }
    struct api_run *run = object;
    memset(run, 0, sizeof *run);
    run->runtime = runtime;
    run->engine = stmt->engine;
    run->conn = stmt->conn;
    run->stmt = stmt;
    run->account = account;
    run->grant = grant;
    run->chunk = chunk;
    run->credit = api_stmt_credit(stmt);
    run->ahead_want = 1;
    run->summary.struct_size = sizeof run->summary;
    base_error_set(&run->error, CN_OK, 0, nullptr);
    run->vals.zones = val_tz_table();
    run->vals.pool = run->engine->pool;
    run->ctx = (struct exec_ctx){
        .run = {.runtime = runtime->mem,
                .account = account,
                .temp = run->engine->temp,
                .pool = run->engine->pool,
                .cancel = &run->cancelled,
                .error = &run->error,
                .events = run->engine->events},
        .counts = run->counts,
        .sch = runtime->sch,
        .arena = &run->arena,
        .vals = &run->vals,
        .funcs = run->engine->funcs,
        .param = run_param,
        .host_source = run_host_source,
        .host_sink = run_host_sink,
        .param_ctx = run,
        // A host vetted the text of a template, while a restricted connection's own text reaches no file.
        .fs = atomic_load_explicit(&stmt->conn->restrict_mode, memory_order_acquire) != 0 && !stmt->from_template
                  ? &run->engine->no_fs
                  : &run->engine->fs,
        .host = &run->engine->alg,
        .clock_utc_ns = (int64_t)os_now_wall_ns(),
        .n_workers = runtime->threads,
    };
    run->phase_start_ns = os_now_monotonic_ns();
    run->start_ns = run->phase_start_ns;
    status = os_random(&run->ctx.seed, sizeof run->ctx.seed);
    if (status == CN_OK) status = sch_owner_open(runtime->sch, api_stmt_tickets(stmt), &run->conn->cancel, &run->owner);
    if (status != CN_OK) {
        run_free(run);
        return base_error_set(error, status, 0, "the statement could not start");
    }
    run->ctx.owner = run->owner;
    *out = run;
    return CN_OK;
}

/* The values bound now, copied so that a later bind changes only the next execution, and their types for the
 * compile. */
static cn_status run_params_snapshot(struct api_run *run)
{
    const struct api_stmt *stmt = run->stmt;
    if (stmt->n_params == 0) return CN_OK;
    mem_runtime *mem = run->runtime->mem;
    CN_TRY(api_table_alloc(mem, &run->chunk, stmt->n_params, sizeof(struct api_param), &run->params));
    CN_TRY(api_table_alloc(mem, &run->chunk, stmt->n_params, sizeof(struct lang_param), &run->param_types));
    run->n_params = stmt->n_params;
    for (uint32_t i = 0; i < stmt->n_params; i++) {
        API_PARAM(run, i) = API_PARAM(stmt, i);
        // The run takes a bound Arrow stream, because it can be read only once.
        if (API_PARAM(stmt, i).host_kind == API_HOST_ARROW) API_PARAM(run->stmt, i).host.arrow.release = nullptr;
        // Parameter i has entry i. An unbound one has no type.
        *(struct lang_param *)api_table_at(&run->param_types, i) = (struct lang_param){0};
        run->types.n = i + 1;
        if (API_PARAM(stmt, i).value == nullptr) continue;
        void *copy = nullptr;
        CN_TRY(api_chunk_alloc(mem, &run->chunk, API_PARAM(stmt, i).value_len, &copy));
        memcpy(copy, API_PARAM(stmt, i).value, API_PARAM(stmt, i).value_len);
        API_PARAM(run, i).value = copy;
        uint8_t tag = API_PARAM(stmt, i).value[0];
        uint32_t tags =
            tag == FMT_TAG_TRUE || tag == FMT_TAG_FALSE ? 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE : 1u << tag;
        *(struct lang_param *)api_table_at(&run->param_types, i) = (struct lang_param){.types = tags};
    }
    run->types.pages = (const struct lang_param *const *)run->param_types.pages;
    run->types.per_page = run->param_types.per_page;
    for (uint32_t i = 0; i < stmt->n_params; i++)
        if (API_PARAM(stmt, i).host_kind != API_HOST_NONE)
            return sch_handoff_init(run->runtime->mem, run->account, &run->handoff);
    return CN_OK;
}

cn_status api_text_copy(void *ctx, uint64_t offset, uint8_t *dst, uint32_t n)
{
    const struct api_text *text = ctx;
    memcpy(dst, text->bytes + offset, n);
    return CN_OK;
}

cn_status api_stmt_compile(struct api_runtime *runtime, struct api_conn *conn, uint32_t lang, uint32_t flags,
                           uint64_t len, api_text_fill_fn *fill, void *fill_ctx, struct tmp_stream *tail,
                           struct api_stmt **out, struct base_error *error)
{
    *out = nullptr;
    uint64_t pieces = tail ? 1 : (len + API_TEXT_PIECE - 1) / API_TEXT_PIECE;
    mem_account account = 0;
    mem_chunk chunk = {0};
    struct api_stmt *stmt = nullptr;
    struct api_run *run = nullptr;
    struct txn *own = nullptr;
    void *object = nullptr;
    uint32_t want = pieces / 2 + 4 > UINT16_MAX ? UINT16_MAX : (uint32_t)(pieces / 2 + 4);
    cn_status status = pieces > MEM_CHUNK_ALLOC_MAX / sizeof(uint8_t *) ? CN_ERR_MEMORY_LIMIT : CN_OK;
    if (status != CN_OK) base_error_set(error, status, 0, "the statement text is larger than the memory limit allows");
    if (status == CN_OK) {
        status = api_account_open(runtime, conn_engine(runtime, conn)->busy_timeout_ms, conn, 1, want, &account);
        if (status == CN_OK) mem_account_owner(runtime->mem, account, conn);
        if (status == CN_OK) status = mem_chunk_init(runtime->mem, account, &chunk);
        if (status == CN_OK) status = mem_chunk_alloc(&chunk, sizeof *stmt, 8, &object);
        if (status == CN_OK) {
            stmt = object;
            *stmt = (struct api_stmt){.conn = conn,
                                      .engine = conn_engine(runtime, conn),
                                      .lang = lang,
                                      .flags = flags,
                                      .account = account,
                                      .text_len = len};
            status = mem_chunk_alloc(&chunk, (uint32_t)(pieces * sizeof(uint8_t *)), 8, &object);
            stmt->pieces = object;
        }
        for (uint64_t i = 0; status == CN_OK && i < pieces; i++) {
            uint64_t part = len - i * API_TEXT_PIECE < API_TEXT_PIECE ? len - i * API_TEXT_PIECE : API_TEXT_PIECE;
            status = mem_chunk_alloc(&chunk, (uint32_t)part, 1, &object);
            // Each piece takes a slab of its own, so a long text outgrows the grant the account opened with.
            while (status == CN_ERR_NO_GRANT && mem_grant_grow(runtime->mem, account, 1))
                status = mem_chunk_alloc(&chunk, (uint32_t)part, 1, &object);
            if (status != CN_OK) break;
            status = fill(fill_ctx, i * API_TEXT_PIECE, object, (uint32_t)part);
            if (status != CN_OK) break;
            stmt->pieces[i] = object;
            if (i == 0 && lang == CN_LANG_OPENCYPHER) stmt->flags |= text_prefix_flag(object, part);
        }
        if (status != CN_OK)
            status = base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                                    status == CN_ERR_BUSY        ? "other statements hold the memory: read or close "
                                                                   "their results"
                                    : status == CN_ERR_CANCELLED ? "the statement was cancelled"
                                                                 : "no memory for the statement");
    }
    if (status == CN_OK) {
        if (tail) {
            stmt->tail = *tail;
            *tail = (struct tmp_stream){0};
        }
        stmt->chunk = chunk;
        status = run_new(runtime, stmt, &run, error);
    }
    if (status == CN_OK) {
        // Names bind against the snapshot of the open transaction, or against a snapshot of their own.
        run->txn = conn->txn;
        if (run->txn == nullptr) {
            status = txn_begin(ckpt_txn_mgr(stmt->engine->ckpt), TXN_READ_ONLY, nullptr, stmt->engine->busy_timeout_ms,
                               &own);
            run->txn = own;
            if (status != CN_OK) base_error_set(error, status, 0, "no snapshot for the compile");
        }
        run->ctx.txn = run->txn;
        if (status == CN_OK) {
            status = run_task(run, API_OP_PREPARE, true);
            if (status != CN_OK) *error = run->error;
        }
        if (own != nullptr) txn_rollback(own);
        run->txn = nullptr;
        (void)run_task(run, API_OP_DESTROY, false);
        run_free(run);
        chunk = stmt->chunk; // the compile added the parameter table
    }
    if (status == CN_OK) {
        *out = stmt;
    } else if (account != 0) {
        if (stmt) api_text_drop(stmt->engine, &stmt->tail);
        if (chunk.first != nullptr) mem_chunk_deinit(&chunk);
        mem_account_close(runtime->mem, account);
    }
    return status;
}

cn_status cn_prepare(cn_conn handle, uint32_t lang, const char *text, uint64_t len, uint32_t flags, cn_stmt *out,
                     cn_error *err)
{
    struct base_error error;
    struct api_call call;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr || (text == nullptr && len != 0) || (flags & ~(CN_EXPLAIN | CN_PROFILE)) != 0) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0,
                       "out is null, text is null with a length, or flags holds an unknown bit");
        return api_error_out(err, &error);
    }
    out->v = 0;
    if (api_call_open(&call, handle.v, CN_KIND_CONN, &error) != CN_OK) return api_error_out(err, &error);
    struct api_runtime *runtime = call.runtime;
    struct api_conn *conn = call.conn;
    atomic_store_explicit(&conn->state, CN_PROGRESS_COMPILING, memory_order_relaxed);
    cn_status status = conn->dead ? CN_ERR_MISUSE
                       : (atomic_load_explicit(&conn->restrict_mode, memory_order_acquire) & CN_CONN_TEMPLATES_ONLY)
                           ? CN_ERR_NOT_ALLOWED
                           : CN_OK;
    if (status != CN_OK)
        base_error_set(&error, status, 0,
                       status == CN_ERR_MISUSE ? "the connection's commit outcome is unknown: disconnect"
                                               : "this connection runs templates only");
    struct api_stmt *stmt = nullptr;
    struct api_text source = {.bytes = text};
    if (status == CN_OK)
        status = api_stmt_compile(runtime, conn, lang, flags, len, api_text_copy, &source, nullptr, &stmt, &error);
    if (status == CN_OK) {
        status = api_handle_new(runtime, CN_KIND_STMT, stmt, call.slot, &out->v);
        if (status != CN_OK) {
            api_stmt_destroy(runtime, stmt);
            base_error_set(&error, status, 0, "the handle table is full");
        }
    }
    api_call_close(&call);
    return api_error_out(err, &error);
}

void api_stmt_destroy(struct api_runtime *runtime, void *object)
{
    struct api_stmt *stmt = object;
    mem_account account = stmt->account;
    mem_chunk chunk = stmt->chunk;
    api_text_drop(stmt->engine, &stmt->tail);
    api_graph_clear(runtime, &stmt->operation);
    api_writer_stmt_destroy(runtime, stmt);
    for (uint32_t i = 0; i < stmt->n_params; i++) api_param_unhost(&API_PARAM(stmt, i));
    mem_chunk_deinit(&chunk);
    mem_account_close(runtime->mem, account);
}

cn_status cn_stmt_close(cn_stmt stmt)
{
    return api_handle_close(stmt.v, CN_KIND_STMT, nullptr);
}

cn_status cn_stmt_set_text(cn_stmt handle, uint32_t option, const char *text, uint64_t len, cn_error *err)
{
    struct base_error error;
    struct api_call call;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (option != CN_STMT_GRAPHQL_OPERATION || (text == nullptr && len != 0)) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "the option is unknown, or text is null with a length");
        return api_error_out(err, &error);
    }
    if (api_call_open(&call, handle.v, CN_KIND_STMT, &error) != CN_OK) return api_error_out(err, &error);
    struct api_stmt *stmt = call.object;
    if (stmt->lang != CN_LANG_GRAPHQL) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "only a GraphQL statement has an operation to name");
    } else {
        struct api_graph_name name = {0};
        struct api_text source = {.bytes = text};
        cn_status status =
            len == 0 ? CN_OK
                     : name_save(call.runtime, stmt->engine->busy_timeout_ms, len, api_text_copy, &source, &name);
        if (status == CN_OK) {
            api_graph_clear(call.runtime, &stmt->operation);
            stmt->operation = name;
            stmt->plan.valid = false;
        } else {
            api_graph_clear(call.runtime, &name);
            base_error_set(&error, status, 0, "no memory for the operation's name");
        }
    }
    api_call_close(&call);
    return api_error_out(err, &error);
}

cn_status api_stmt_plan_has(cn_stmt handle, uint16_t op, bool *out)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    CN_TRY(api_object_begin(handle.v, CN_KIND_STMT, nullptr, &runtime, &object, nullptr));
    const uint64_t *ops = ((struct api_stmt *)object)->ops;
    *out = op < 128 && (ops[op / 64] >> (op % 64) & 1) != 0;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_stmt_compiles(cn_stmt handle, uint64_t *out)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    CN_TRY(api_object_begin(handle.v, CN_KIND_STMT, nullptr, &runtime, &object, nullptr));
    *out = ((struct api_stmt *)object)->compiles;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status api_stmt_temp_extents(cn_stmt handle, uint64_t *out)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    CN_TRY(api_object_begin(handle.v, CN_KIND_STMT, nullptr, &runtime, &object, nullptr));
    struct tmp_stats stats;
    tmp_space_stats(((struct api_stmt *)object)->engine->temp, &stats);
    *out = stats.extents_used;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status cn_stmt_param_count(cn_stmt handle, uint32_t *n)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (n == nullptr) return CN_ERR_ARGUMENT;
    *n = 0;
    CN_TRY(api_object_begin(handle.v, CN_KIND_STMT, nullptr, &runtime, &object, nullptr));
    *n = ((struct api_stmt *)object)->n_params;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status cn_stmt_param_name(cn_stmt handle, uint32_t index, uint64_t offset, char *buf, uint32_t cap, uint32_t *n,
                             uint64_t *len)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (n == nullptr || (buf == nullptr && cap != 0)) return CN_ERR_ARGUMENT;
    *n = 0;
    if (len != nullptr) *len = 0;
    cn_status status = api_object_begin(handle.v, CN_KIND_STMT, nullptr, &runtime, &object, nullptr);
    if (status != CN_OK) return status;
    const struct api_stmt *stmt = object;
    if (index >= stmt->n_params || offset > API_PARAM(stmt, index).name.len) {
        status = CN_ERR_ARGUMENT;
    } else {
        *n = api_pieces_copy(&API_PARAM(stmt, index).name, offset, (uint8_t *)buf, cap);
        if (len != nullptr) *len = API_PARAM(stmt, index).name.len;
    }
    api_object_end(runtime, handle.v);
    return status;
}

struct bind_sink {
    struct val_sink base;
    uint8_t *bytes;
    uint32_t len;
};

static cn_status bind_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct bind_sink *out = (struct bind_sink *)sink;
    if (n > API_PARAM_BYTES - out->len) return CN_ERR_UNSUPPORTED;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* What encode writes becomes the bound value of the parameter name (or at index if
 * index is not API_PARAM_BY_NAME), or the parameter at index. */
static cn_status stmt_bind(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index,
                           cn_status (*encode)(void *ctx, struct val_sink *sink), void *encode_ctx)
{
    struct api_call call;
    if (name == nullptr && name_len != 0) return CN_ERR_ARGUMENT;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_STMT, nullptr));
    struct api_stmt *stmt = call.object;
    cn_status status = CN_ERR_ARGUMENT;
    for (uint32_t i = 0; i < stmt->n_params; i++) {
        struct api_param *param = &API_PARAM(stmt, i);
        if (index != API_PARAM_BY_NAME ? i != index : !api_pieces_equal(&param->name, (const uint8_t *)name, name_len))
            continue;
        uint8_t staged[API_PARAM_BYTES];
        struct bind_sink sink = {.base.write = bind_write, .bytes = staged};
        status = encode(encode_ctx, &sink.base);
        if (status != CN_OK) break;
        if (param->value == nullptr) {
            void *room = nullptr;
            status = api_chunk_alloc(call.runtime->mem, &stmt->chunk, API_PARAM_BYTES, &room);
            if (status != CN_OK) break;
            param->value = room;
        }
        api_param_unhost(param);
        api_lobs_rebind(call.runtime, stmt, i);
        memcpy(param->value, staged, sink.len);
        param->value_len = sink.len;
        param->n_literals = 0;
        break;
    }
    api_call_close(&call);
    return status;
}

enum : uint32_t { BIND_PIECE = 65536 };

/* A value whose encoding would not fit in the staged bind, or an RDF literal, whose datatype id the writer locates: the
 * statement's value writer takes it, a string or bytes in pieces. */
static cn_status bind_streamed(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index,
                               const cn_value *value)
{
    cn_value_writer writer;
    cn_value whole = *value;
    const bool text = value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES;
    if (text) whole.flags |= CN_VALUE_LARGE;
    CN_TRY(index == API_PARAM_BY_NAME ? cn_bind_value_begin(handle, name, name_len, &writer)
                                      : cn_cli_bind_value_begin_at(handle, index, &writer));
    cn_status status = cn_value_writer_scalar(writer, &whole);
    for (uint64_t off = 0; text && status == CN_OK && off < value->u.bytes.len; off += BIND_PIECE) {
        uint64_t left = value->u.bytes.len - off;
        status =
            cn_value_writer_bytes(writer, value->u.bytes.ptr + off, left < BIND_PIECE ? (uint32_t)left : BIND_PIECE);
    }
    if (status == CN_OK) status = cn_value_writer_end(writer);
    if (status != CN_OK) (void)cn_value_writer_close(writer);
    return status;
}

static cn_status value_encode(void *ctx, struct val_sink *sink)
{
    return api_value_encode(ctx, sink);
}

cn_status cn_bind_value(cn_stmt handle, const char *name, uint64_t name_len, const cn_value *value)
{
    if (value == nullptr) return CN_ERR_ARGUMENT;
    bool text = value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES;
    if (text && !(value->flags & CN_VALUE_LARGE) && value->u.bytes.len > FMT_INLINE_VALUE_MAX)
        return bind_streamed(handle, name, name_len, API_PARAM_BY_NAME, value);
    // 2,000 digits take 223 limbs, or 892 bytes. The head of a vector takes 5.
    if (value->flags == 0 && ((value->type == CN_TYPE_DECIMAL && value->u.decimal.digits_len > 2000) ||
                              (value->type == CN_TYPE_VECTOR && (uint64_t)value->u.vector.dim * 8 > 990)))
        return bind_streamed(handle, name, name_len, API_PARAM_BY_NAME, value);
    if (value->type == CN_TYPE_RDF_TERM &&
        (value->u.term.kind == CN_RDF_LITERAL || value->u.term.lexical_len > FMT_INLINE_VALUE_MAX))
        return bind_streamed(handle, name, name_len, API_PARAM_BY_NAME, value);
    return stmt_bind(handle, name, name_len, API_PARAM_BY_NAME, value_encode, (void *)(uintptr_t)value);
}

struct bind_text {
    uint32_t type;
    cn_slice text;
};

static cn_status bind_text_encode(void *ctx, struct val_sink *sink)
{
    const struct bind_text *bind = ctx;
    const struct base_src src = base_src_slice(&bind->text);
    val_ref value = {.tag = FMT_TAG_NULL};
    switch (bind->type) {
    case CN_TYPE_NULL:
        if (bind->text.len != 0) return CN_ERR_ARGUMENT;
        break;
    case CN_TYPE_STRING: value = (val_ref){.tag = FMT_TAG_STRING, .u.s = bind->text}; break;
    case CN_TYPE_BOOL:
        if (bind->text.len == 4 && memcmp(bind->text.ptr, "true", 4) == 0)
            value.tag = FMT_TAG_TRUE;
        else if (bind->text.len == 5 && memcmp(bind->text.ptr, "false", 5) == 0)
            value.tag = FMT_TAG_FALSE;
        else
            return CN_ERR_ARGUMENT;
        break;
    case CN_TYPE_INT64: {
        uint64_t magnitude = 0, at = 0;
        bool negative = bind->text.len > 0 && bind->text.ptr[0] == '-';
        if (negative || (bind->text.len > 0 && bind->text.ptr[0] == '+')) at = 1;
        if (at == bind->text.len) return CN_ERR_ARGUMENT;
        for (; at < bind->text.len; at++) {
            uint8_t digit = (uint8_t)(bind->text.ptr[at] - '0');
            if (digit > 9 || magnitude > (UINT64_MAX - digit) / 10) return CN_ERR_ARGUMENT;
            magnitude = magnitude * 10 + digit;
        }
        if (magnitude > (uint64_t)INT64_MAX + (negative ? 1 : 0)) return CN_ERR_ARGUMENT;
        value = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude};
        break;
    }
    case CN_TYPE_FLOAT64:
        value.tag = FMT_TAG_FLOAT;
        CN_TRY(val_float_parse(&src, &value.u.f));
        break;
    case CN_TYPE_DECIMAL: return val_dec_parse(&src, sink);
    case CN_TYPE_UUID: {
        if (bind->text.len != 36) return CN_ERR_ARGUMENT;
        const uint8_t *p = bind->text.ptr;
        for (unsigned i = 0; i < 16; i++) {
            if ((i == 4 || i == 6 || i == 8 || i == 10) && *p++ != '-') return CN_ERR_ARGUMENT;
            int hi = base_hex_digit(p[0]), lo = base_hex_digit(p[1]);
            if (hi < 0 || lo < 0) return CN_ERR_ARGUMENT;
            value.u.raw[i] = (uint8_t)(hi * 16 + lo);
            p += 2;
        }
        value.tag = FMT_TAG_UUID;
        break;
    }
    case CN_TYPE_DATE: return val_temporal_parse(FMT_TAG_DATE, bind->text, sink);
    case CN_TYPE_LOCAL_TIME: return val_temporal_parse(FMT_TAG_LOCAL_TIME, bind->text, sink);
    case CN_TYPE_TIME: return val_temporal_parse(FMT_TAG_TIME, bind->text, sink);
    case CN_TYPE_LOCAL_DATETIME: return val_temporal_parse(FMT_TAG_LOCAL_DATETIME, bind->text, sink);
    case CN_TYPE_DATETIME: return val_temporal_parse(FMT_TAG_DATETIME, bind->text, sink);
    case CN_TYPE_DURATION: return val_temporal_parse(FMT_TAG_DURATION, bind->text, sink);
    default: return CN_ERR_UNSUPPORTED;
    }
    return val_encode(&value, sink);
}

static cn_status bind_text_at(cn_stmt handle, const char *name, uint64_t name_len, uint32_t index, uint32_t type,
                              const char *text, uint64_t len, cn_error *err)
{
    struct base_error error;
    struct bind_text bind = {.type = type, .text = {(const uint8_t *)text, len}};
    cn_value string = {.type = CN_TYPE_STRING};
    string.u.bytes.ptr = (const uint8_t *)text;
    string.u.bytes.len = len;
    cn_status status = text == nullptr && len != 0 ? CN_ERR_ARGUMENT
                       : type == CN_TYPE_JSON      ? api_bind_json(handle, name, name_len, index, bind.text.ptr, len)
                       : type == CN_TYPE_STRING && len > FMT_INLINE_VALUE_MAX - 16
                           ? bind_streamed(handle, name, name_len, index, &string)
                           : stmt_bind(handle, name, name_len, index, bind_text_encode, &bind);
    base_error_set(
        &error, status, 0,
        status == CN_OK                    ? nullptr
        : status == CN_ERR_HANDLE_CLOSED   ? "the statement handle is closed or invalid"
        : status == CN_ERR_BUSY_CONNECTION ? "another call runs on this connection"
        : status == CN_ERR_MEMORY_LIMIT    ? "no memory for the value"
        : status == CN_ERR_BUSY            ? "no memory or scheduler slot came free in time"
        : status == CN_ERR_CANCELLED       ? "the bind was cancelled, or ran past the statement's CN_STMT_TIMEOUT_MS"
        : status == CN_ERR_UNSUPPORTED     ? "this type or a value this long cannot be bound yet"
                                           : "the text is not a value of that type, or no parameter has the name");
    return api_error_out(err, &error);
}

cn_status cn_bind_text(cn_stmt handle, const char *name, uint64_t name_len, uint32_t type, const char *text,
                       uint64_t len, cn_error *err)
{
    return bind_text_at(handle, name, name_len, API_PARAM_BY_NAME, type, text, len, err);
}

cn_status cn_cli_bind_text_at(cn_stmt handle, uint32_t index, uint32_t type, const char *text, uint64_t len,
                              cn_error *err)
{
    return index == API_PARAM_BY_NAME ? CN_ERR_ARGUMENT : bind_text_at(handle, nullptr, 0, index, type, text, len, err);
}

static uint64_t snapshot_deadline(const struct api_engine *engine, bool read_only)
{
    uint32_t ms = read_only ? engine->options.max_snapshot_age_ms : engine->options.max_txn_age_ms;
    return ms == 0 ? 0 : os_now_monotonic_ns() + (uint64_t)ms * 1000000;
}

static bool snapshot_expired(uint64_t deadline)
{
    return deadline != 0 && os_now_monotonic_ns() >= deadline;
}

static cn_status expiry_error(struct base_error *error, bool read_only)
{
    return read_only ? base_error_set(error, CN_ERR_SNAPSHOT_EXPIRED, 0, "the read passed max_snapshot_age_ms")
                     : base_error_set(error, CN_ERR_TXN_ABORTED, 0, "the transaction passed max_txn_age_ms");
}

/* The transaction an execution runs in: the connection's, or its own. */
static cn_status execute_txn(struct api_run *run, struct api_stmt *stmt, struct base_error *error)
{
    struct api_conn *conn = run->conn;
    uint32_t restricted = atomic_load_explicit(&conn->restrict_mode, memory_order_acquire);
    if (!stmt->read_only && (restricted & CN_CONN_READ_ONLY))
        return base_error_set(error, CN_ERR_NOT_ALLOWED, 0, "this connection runs read-only statements only");
    run->read_only = conn->txn != nullptr ? conn->txn_read_only : stmt->read_only;
    run->own_txn = conn->txn == nullptr;
    run->txn = conn->txn;
    if (run->own_txn) {
        uint32_t flags = TXN_AUTOCOMMIT | (run->read_only ? TXN_READ_ONLY : 0);
        if (!run->read_only && conn->retry_edits) flags |= TXN_EDIT_ONLY;
        cn_status status = api_engine_begin(run->engine, flags, &conn->cancel, &run->txn);
        if (status != CN_OK) return base_error_set(error, status, 0, "the statement's transaction could not begin");
        if (flags & TXN_EDIT_ONLY) conn->retry_edits = false;
        // Its batches read elements at its view while they live (11-values-api.md, Batch lease).
        if (run->read_only) run->view = run->txn;
        if (run->read_only) run->snapshot_deadline_ns = snapshot_deadline(run->engine, true);
    } else {
        run->snapshot_deadline_ns = conn->snapshot_deadline_ns;
        run->txn_seq = conn->txn_seq;
        if (run->read_only) {
            run->view = run->txn;
            view_join(run->runtime, &conn->views, &run->view_link);
        }
    }
    run->ctx.txn = run->txn;
    run->ctx.autocommit = run->own_txn;
    run->ctx.profile = run_profiling(run);
    run->ctx.commit_point = run->own_txn && !run->read_only && !run->ctx.profile ? run_commit_point : nullptr;
    return CN_OK;
}

static cn_status conn_txn_end(struct api_runtime *runtime, struct api_conn *conn, bool commit,
                              struct cn_commit_info *info);

static cn_status gql_error(struct base_error *error, cn_status status, const char *code, const char *message)
{
    base_error_set(error, status, 0, message);
    (void)snprintf(error->language_code, sizeof error->language_code, "%s", code);
    return status;
}

/* GQL: START TRANSACTION, or a COMMIT or ROLLBACK with no transaction open, begins a transaction on the connection, and
 * the program's body runs in it. */
static cn_status gql_begin(struct api_runtime *runtime, struct api_conn *conn, const struct lang_actions *act,
                           bool *began, struct base_error *error)
{
    *began = false;
    if (act->begin != 0 && conn->txn != nullptr)
        return gql_error(error, CN_ERR_MISUSE, "25G01", "a transaction is already open on this connection");
    if (conn->txn != nullptr || (act->begin == 0 && act->end == 0)) return CN_OK;
    const bool restricted = (atomic_load_explicit(&conn->restrict_mode, memory_order_acquire) & CN_CONN_READ_ONLY) != 0;
    if (restricted && act->begin == LANG_TXN_READ_WRITE)
        return gql_error(error, CN_ERR_NOT_ALLOWED, "25G03", "this connection begins read-only transactions only");
    const bool read_only = act->begin == LANG_TXN_READ_ONLY || restricted;
    struct api_engine *engine = conn_engine(runtime, conn);
    cn_status status = api_engine_begin(engine, read_only ? TXN_READ_ONLY : 0, nullptr, &conn->txn);
    if (status != CN_OK) return base_error_set(error, status, 0, "the transaction could not begin");
    conn->txn_read_only = read_only;
    conn->snapshot_deadline_ns = snapshot_deadline(engine, read_only);
    conn->txn_seq++;
    *began = true;
    return CN_OK;
}

/* GQL, once the body ran: a failure rolls back the transaction the program began; else COMMIT or ROLLBACK ends the
 * connection's transaction and the session commands take effect. */
static cn_status gql_end(struct api_runtime *runtime, struct api_conn *conn, struct api_stmt *stmt, struct api_run *run,
                         cn_status status, bool began, struct base_error *error)
{
    const struct lang_actions *act = &stmt->gql;
    if (status != CN_OK) {
        if (error->code == CN_ERR_NOT_ALLOWED && conn->txn != nullptr && conn->txn_read_only)
            (void)snprintf(error->language_code, sizeof error->language_code, "%s", "25G03");
        if (began && conn->txn != nullptr) (void)conn_txn_end(runtime, conn, false, nullptr);
        return status;
    }
    if (act->end != 0 && conn->txn != nullptr) {
        struct cn_commit_info info = {0};
        status = conn_txn_end(runtime, conn, act->end == LANG_TXN_COMMIT, &info);
        if (status == CN_COMMIT_UNKNOWN) conn->dead = true;
        if (status != CN_OK) {
            (void)commit_error(error, status, conn->txn != nullptr, info.token);
            // GQLSTATUS 40003: statement completion unknown.
            (void)snprintf(error->language_code, sizeof error->language_code, "%s",
                           status == CN_COMMIT_UNKNOWN ? "40003" : "40000");
            return status;
        }
        run->summary.csn = info.csn;
        // Its batches read elements at a view begun right after the commit, as an autocommit write's do; a read-only
        // transaction's run keeps that transaction as its view.
        if (run->summary.rows != 0 && run->view == nullptr)
            (void)txn_begin(ckpt_txn_mgr(run->engine->ckpt), TXN_READ_ONLY, nullptr, run->engine->busy_timeout_ms,
                            &run->view);
    }
    if (act->session != 0) api_graph_clear(runtime, &conn->gql_graph);
    if (act->session == LANG_SESSION_SET_GRAPH) {
        conn->gql_graph = run->gql_set;
        run->gql_set = (struct api_graph_name){0};
    }
    if (act->session == LANG_SESSION_CLOSE && conn->txn != nullptr) (void)conn_txn_end(runtime, conn, false, nullptr);
    return CN_OK;
}

cn_status cn_execute(cn_stmt handle, cn_result *out, cn_error *err)
{
    struct base_error error;
    struct api_call call;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    out->v = 0;
    if (api_call_open(&call, handle.v, CN_KIND_STMT, &error) != CN_OK) return api_error_out(err, &error);
    struct api_stmt *stmt = call.object;
    struct api_conn *conn = call.conn;
    struct api_run *run = nullptr;
    atomic_store_explicit(&conn->state, CN_PROGRESS_RUNNING, memory_order_relaxed);
    cn_status status = CN_OK;
    if (conn->dead)
        status = base_error_set(&error, CN_ERR_MISUSE, 0, "the connection's commit outcome is unknown: disconnect");
    else if (conn->txn != nullptr && snapshot_expired(conn->snapshot_deadline_ns))
        status = expiry_error(&error, conn->txn_read_only);
    else if (atomic_load_explicit(&stmt->result_open, memory_order_acquire) != 0)
        status = base_error_set(&error, CN_ERR_MISUSE, 0, "the statement has an open result: close it first");
    // The result's slot is taken before anything runs: once a write commits, only its outcome can be reported.
    uint32_t slot = UINT32_MAX;
    if (status == CN_OK && api_slot_reserve(call.runtime, &slot) != CN_OK)
        status = base_error_set(&error, CN_ERR_BUSY, 0, "the handle table is full");
    bool began = false;
    if (status == CN_OK && stmt->lang == CN_LANG_GQL)
        status = gql_begin(call.runtime, conn, &stmt->gql, &began, &error);
    const uint64_t start_ns = os_now_monotonic_ns();
    for (uint32_t attempt = 0; status == CN_OK && attempt < 2; attempt++) {
        status = run_new(call.runtime, stmt, &run, &error);
        if (status != CN_OK) break;
        run->host_poll_ns = start_ns + (uint64_t)conn->interrupt_ms * 1000000u;
        run->deadline_ns = api_deadline_ns(start_ns, stmt->timeout_ms);
        status = run_params_snapshot(run);
        if (status != CN_OK) base_error_set(&error, CN_ERR_MEMORY_LIMIT, 0, "no memory for the parameter values");
        if (status == CN_OK) status = execute_txn(run, stmt, &error);
        if (status == CN_OK) {
            status = run_task(run, API_OP_EXECUTE, true);
            if (status != CN_OK) error = run->error;
        }
        if (status == CN_OK) break;
        // A host source that has been read once cannot be read again from its start.
        bool again = run->retry_writes && run->handoff.slab.ptr == nullptr;
        bool unknown = run->txn_unknown;
        if (run->own_txn && run->txn != nullptr) {
            if (run->txn != run->view) txn_rollback(run->txn); // execute_txn began it and no task ran
            run->txn = nullptr;
        }
        (void)run_task(run, API_OP_DESTROY, false);
        run_free(run);
        run = nullptr;
        if (unknown) conn->dead = true;
        if (!again) break;
        stmt->read_only = false;
        base_error_set(&error, CN_OK, 0, nullptr);
        status = CN_OK;
    }
    if (status == CN_OK && run == nullptr)
        status = base_error_set(&error, CN_ERR_INTERNAL, 0, "the statement's write proof changed twice");
    if (stmt->lang == CN_LANG_GQL) {
        status = gql_end(call.runtime, conn, stmt, run, status, began, &error);
        if (status != CN_OK && run != nullptr) {
            (void)run_task(run, API_OP_DESTROY, false);
            run_free(run);
            run = nullptr;
        }
    }
    // An autocommit write that returned rows: its batches read elements at a view begun right after its commit. Without
    // such a view, those reads are CN_ERR_HANDLE_CLOSED.
    if (status == CN_OK && run->own_txn && !run->read_only && run->summary.rows != 0)
        (void)txn_begin(ckpt_txn_mgr(run->engine->ckpt), TXN_READ_ONLY, nullptr, run->engine->busy_timeout_ms,
                        &run->view);
    if (status == CN_OK) {
        status = api_handle_publish(call.runtime, slot, CN_KIND_RESULT, run, call.slot, &out->v);
        if (status != CN_OK) {
            base_error_set(&error, status, 0, "the database was closed during the call");
            (void)run_task(run, API_OP_DESTROY, false);
            run_free(run);
        } else {
            atomic_store_explicit(&stmt->result_open, 1, memory_order_release);
            atomic_fetch_add_explicit(&stmt->results, 1, memory_order_relaxed);
        }
    } else if (slot != UINT32_MAX) {
        api_slot_unreserve(call.runtime, slot);
    }
    api_call_close(&call);
    return api_error_out(err, &error);
}

/* The batch an Arrow stream gave back, else the next one made ahead, or null when there is none. The credit bounds what
 * the host holds, whether made ahead or not. */
static struct api_batch *run_take(struct api_run *run, cn_status *status)
{
    lists_lock(run);
    struct api_batch *batch = run->resumed;
    run->resumed = nullptr;
    if (batch == nullptr && run->ahead != nullptr) {
        if (run->outstanding - run->n_ahead - run->n_released >= run->credit) {
            *status = CN_ERR_RESULT_CREDIT;
        } else {
            batch = run->ahead;
            run->ahead = batch->next;
            run->n_ahead--;
        }
    }
    lists_unlock(run);
    return batch;
}

/* The batches no host will take go back with the released ones. */
static void run_drop_ahead(struct api_run *run)
{
    lists_lock(run);
    if (run->resumed != nullptr) {
        run->resumed->next = run->ahead;
        run->ahead = run->resumed;
        run->resumed = nullptr;
    }
    while (run->ahead != nullptr) {
        struct api_batch *batch = run->ahead;
        run->ahead = batch->next;
        batch->next = run->released;
        run->released = batch;
    }
    run->n_ahead = 0;
    lists_unlock(run);
}

void api_result_destroy(struct api_runtime *, void *object)
{
    struct api_run *run = object;
    struct api_stmt *stmt = run->stmt;
    run_drop_ahead(run);
    (void)run_task(run, API_OP_DESTROY, false);
    run_free(run);
    atomic_fetch_sub_explicit(&stmt->results, 1, memory_order_release);
}

static void result_on_close(struct api_runtime *runtime, void *object)
{
    struct api_run *run = object;
    // A sweep may hold a reference taken before the handle closed: the last one must be the closer's, whose cn_close
    // returns with the file closed. A later sweep passes the handle over.
    const uint32_t turn = atomic_load_explicit(&runtime->park_turn, memory_order_acquire);
    while ((turn & 1) != 0 && atomic_load_explicit(&runtime->park_turn, memory_order_acquire) == turn)
        os_park(&runtime->park_turn, turn, 10);
    lists_lock(run);
    run->closing = true;
    lists_unlock(run);
    run_drop_ahead(run);
    // A task still running for this result ends at its next turn.
    atomic_store_explicit(&run->cancelled, 1, memory_order_release);
    (void)run_task(run, API_OP_CLOSE, false);
    // Batches the host still holds keep only their own slabs. The rest of the grant serves the next statement.
    if (run->outstanding != 0) {
        mem_account_retire(run->runtime->mem, run->account);
        run->retired = true;
    }
    atomic_store_explicit(&run->stmt->result_open, 0, memory_order_release);
}

cn_status cn_result_close(cn_result result)
{
    return api_handle_close(result.v, CN_KIND_RESULT, result_on_close);
}

cn_status cn_result_next(cn_result handle, cn_batch *out, cn_error *err)
{
    struct base_error error;
    struct api_call call;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (out == nullptr) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "out is null");
        return api_error_out(err, &error);
    }
    out->v = 0;
    if (api_call_open(&call, handle.v, CN_KIND_RESULT, &error) != CN_OK) return api_error_out(err, &error);
    struct api_run *run = call.object;
    atomic_store_explicit(&call.conn->state, CN_PROGRESS_RUNNING, memory_order_relaxed);
    if (!run->finished && snapshot_expired(run->snapshot_deadline_ns)) {
        expiry_error(&error, run->read_only);
        api_call_close(&call);
        return api_error_out(err, &error);
    }
    // The batch's slot is taken before a batch leaves the queue, so a full table leaves the rows where they were.
    uint32_t slot = UINT32_MAX;
    if (api_slot_reserve(call.runtime, &slot) != CN_OK) {
        base_error_set(&error, CN_ERR_BUSY, 0, "the handle table is full");
        api_call_close(&call);
        return api_error_out(err, &error);
    }
    cn_status status = CN_OK;
    // A cancelled run answers through its task.
    struct api_batch *batch = sch_cancelled(run->owner) ? nullptr : run_take(run, &status);
    if (status == CN_OK && batch == nullptr) {
        status = run_task(run, API_OP_NEXT, true);
        if (status == CN_OK) batch = run_take(run, &status);
    }
    if (status == CN_ERR_RESULT_CREDIT)
        base_error_set(&run->error, status, 0, "release earlier batches of this result first");
    if (status == CN_OK) {
        status = api_handle_publish(call.runtime, slot, CN_KIND_BATCH, batch, call.slot, &out->v);
        if (status != CN_OK) {
            base_error_set(&error, status, 0, "the database was closed during the call");
            api_batch_destroy(call.runtime, batch);
        }
    } else {
        api_slot_unreserve(call.runtime, slot);
        if (status == CN_EOF)
            error.code = CN_EOF;
        else
            error = run->error;
    }
    api_call_close(&call);
    return api_error_out(err, &error);
}

/* The batch goes on its run's released list. A task gives its slab back, and does so now when no other call uses the
 * run. */
void api_batch_destroy(struct api_runtime *runtime, void *object)
{
    struct api_batch *batch = object;
    struct api_run *run = batch->vc.run;
    lists_lock(run);
    const bool resume = batch->resume && !run->closing;
    batch->resume = false;
    if (resume) {
        run->resumed = batch;
        lists_unlock(run);
        return;
    }
    batch->next = run->released;
    run->released = batch;
    run->n_released++;
    const bool closing = run->closing;
    lists_unlock(run);
    // An open result's next request, or its close, gives the slab back, so no task runs for that alone.
    if (!closing || !run_try_lock(run)) return;
    struct sch_request request = {.turn = run_turn, .state = run, .owner = run->owner};
    run->op = API_OP_DRAIN;
    (void)sch_request_run(runtime->sch, &request, 0, nullptr, nullptr);
    run_unlock(run);
}

void api_batch_resume(cn_batch handle, uint32_t row)
{
    struct api_runtime *runtime = nullptr;
    void *object = nullptr;
    if (api_object_begin(handle.v, CN_KIND_BATCH, nullptr, &runtime, &object, nullptr) != CN_OK) return;
    struct api_batch *batch = object;
    batch_lock(batch);
    batch->first += row;
    batch->typed = nullptr;
    batch->resume = true;
    batch_unlock(batch);
    api_object_end(runtime, handle.v);
}

static cn_status result_begin(cn_result handle, struct api_runtime **runtime, struct api_run **run)
{
    return api_object_begin(handle.v, CN_KIND_RESULT, nullptr, runtime, (void **)run, nullptr);
}

cn_status cn_result_column_count(cn_result handle, uint32_t *n)
{
    struct api_runtime *runtime = nullptr;
    struct api_run *run = nullptr;
    if (n == nullptr) return CN_ERR_ARGUMENT;
    *n = 0;
    CN_TRY(result_begin(handle, &runtime, &run));
    *n = run->n_cols;
    api_object_end(runtime, handle.v);
    return CN_OK;
}

cn_status cn_result_column(cn_result handle, uint32_t index, uint64_t *name_len, uint32_t *declared_type)
{
    struct api_runtime *runtime = nullptr;
    struct api_run *run = nullptr;
    if (name_len != nullptr) *name_len = 0;
    if (declared_type != nullptr) *declared_type = CN_TYPE_ANY;
    CN_TRY(result_begin(handle, &runtime, &run));
    cn_status status = index < run->n_cols ? CN_OK : CN_ERR_ARGUMENT;
    if (status == CN_OK && name_len != nullptr) *name_len = API_COL(run, index).name.len;
    if (status == CN_OK && declared_type != nullptr) *declared_type = api_value_column_type(API_COL(run, index).tags);
    api_object_end(runtime, handle.v);
    return status;
}

cn_status cn_result_column_name(cn_result handle, uint32_t index, uint64_t offset, char *buf, uint32_t cap, uint32_t *n)
{
    struct api_runtime *runtime = nullptr;
    struct api_run *run = nullptr;
    if (n == nullptr || (buf == nullptr && cap != 0)) return CN_ERR_ARGUMENT;
    *n = 0;
    CN_TRY(result_begin(handle, &runtime, &run));
    cn_status status = index < run->n_cols && offset <= API_COL(run, index).name.len ? CN_OK : CN_ERR_ARGUMENT;
    if (status == CN_OK) *n = api_pieces_copy(&API_COL(run, index).name, offset, (uint8_t *)buf, cap);
    api_object_end(runtime, handle.v);
    return status;
}

cn_status cn_result_summary(cn_result handle, cn_summary *out)
{
    struct api_runtime *runtime = nullptr;
    struct api_run *run = nullptr;
    uint32_t size = 0;
    CN_TRY(api_out_begin(out, &size));
    CN_TRY(result_begin(handle, &runtime, &run));
    // The summary is whole once the statement has ended, which for a streaming result is at its last batch.
    cn_status status = run->finished ? CN_OK : CN_ERR_MISUSE;
    if (status == CN_OK) {
        cn_summary *sum = &run->summary;
        uint64_t n[BASE_COUNTS];
        for (uint32_t i = 0; i < BASE_COUNTS; i++) n[i] = atomic_load_explicit(&run->counts[i], memory_order_relaxed);
        sum->nodes_created = n[BASE_NODES_CREATED], sum->nodes_deleted = n[BASE_NODES_DELETED];
        sum->relationships_created = n[BASE_RELS_CREATED], sum->relationships_deleted = n[BASE_RELS_DELETED];
        sum->properties_set = n[BASE_PROPS_SET];
        sum->labels_added = n[BASE_LABELS_ADDED], sum->labels_removed = n[BASE_LABELS_REMOVED];
        sum->triples_added = n[BASE_TRIPLES_ADDED], sum->triples_removed = n[BASE_TRIPLES_REMOVED];
        if (size > sizeof run->summary) size = sizeof run->summary;
        memcpy((uint8_t *)out + sizeof size, (const uint8_t *)&run->summary + sizeof size, size - sizeof size);
    }
    api_object_end(runtime, handle.v);
    return status;
}

/* Transactions. */
struct txn_end {
    struct api_engine *engine;
    struct sch_owner *owner;
    struct txn *txn;
    struct cn_commit_info info;
    bool commit;
};

static enum sch_turn_result txn_end_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct txn_end *end = state;
    if (!end->commit) {
        txn_rollback(end->txn);
        *status = CN_OK;
        return SCH_DONE;
    }
    *status = ckpt_commit_owned(end->engine->ckpt, end->txn, wait, &end->info, end->owner);
    if (*status == CN_WAIT) return SCH_WAIT;
    commit_event(end->engine->events, *status, &end->info);
    if (*status == CN_OK) api_engine_maintain(end->engine);
    if (*status == CN_OK)
        txn_end(end->txn);
    else if (*status == CN_COMMIT_UNKNOWN)
        txn_abandon(end->txn);
    else
        txn_rollback(end->txn);
    return SCH_DONE;
}

/* Ends the connection's transaction as a task of the connection, so a cancel reaches a commit that still waits. */
static cn_status conn_txn_end(struct api_runtime *runtime, struct api_conn *conn, bool commit,
                              struct cn_commit_info *info)
{
    if (conn->txn_read_only && !view_leave(runtime, &conn->views)) {
        // Batches still read at it: the last of their runs ends it.
        conn->txn = nullptr;
        if (info != nullptr) *info = (struct cn_commit_info){0};
        return CN_OK;
    }
    bool expired = commit && !conn->txn_read_only && snapshot_expired(conn->snapshot_deadline_ns);
    if (expired) commit = false;
    // A transaction without an id never wrote, so it ends like a read-only one, with nothing to log.
    bool rebuilt = commit && txn_rebuild_get(conn->txn);
    struct txn_end end = {.engine = conn_engine(runtime, conn),
                          .txn = conn->txn,
                          .commit = commit && !conn->txn_read_only && txn_id(conn->txn) != 0};
    struct sch_request request = {.turn = txn_end_turn, .state = &end, .owner = api_engine_owner(end.engine)};
    // A commit that cannot start leaves the transaction open; an end without one always runs.
    if (end.commit) CN_TRY(sch_owner_open(runtime->sch, SCH_TICKETS_DEFAULT, &conn->cancel, &request.owner));
    end.owner = request.owner;
    conn->txn = nullptr;
    cn_status status = end.commit && conn->poll != nullptr
                           ? sch_request_run(runtime->sch, &request, conn->interrupt_ms, conn_poll, conn)
                           : sch_request_run(runtime->sch, &request, 0, nullptr, nullptr);
    // No free task slot: nothing ran, and the transaction must still end.
    while (status == CN_ERR_BUSY && atomic_load(&request.host_word) == 0) {
        os_park(&request.host_word, 0, 1);
        status = sch_request_run(runtime->sch, &request, 0, nullptr, nullptr);
    }
    if (end.commit) sch_owner_close(runtime->sch, request.owner);
    if (rebuilt && status == CN_ERR_CONFLICT) conn->retry_edits = true;
    if (info != nullptr) *info = end.info;
    return expired && status == CN_OK ? CN_ERR_TXN_ABORTED : status;
}

cn_status cn_begin(cn_conn handle, uint32_t flags, cn_error *err)
{
    struct base_error error;
    struct api_call call;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (flags & ~(CN_TXN_READ_ONLY | CN_TXN_SERIALIZABLE)) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "flags holds an unknown CN_TXN_ bit");
        return api_error_out(err, &error);
    }
    if (api_call_open(&call, handle.v, CN_KIND_CONN, &error) != CN_OK) return api_error_out(err, &error);
    struct api_conn *conn = call.conn;
    uint32_t restricted = atomic_load_explicit(&conn->restrict_mode, memory_order_acquire);
    if (conn->dead || conn->txn != nullptr) {
        base_error_set(&error, CN_ERR_MISUSE, 0,
                       conn->dead ? "the connection's commit outcome is unknown: disconnect"
                                  : "a transaction is already open on this connection");
    } else if ((restricted & CN_CONN_READ_ONLY) && !(flags & CN_TXN_READ_ONLY)) {
        base_error_set(&error, CN_ERR_NOT_ALLOWED, 0, "this connection begins read-only transactions only");
    } else {
        struct api_engine *engine = conn_engine(call.runtime, conn);
        uint32_t txn_flags =
            (flags & CN_TXN_READ_ONLY ? TXN_READ_ONLY : 0) | (flags & CN_TXN_SERIALIZABLE ? TXN_SERIALIZABLE : 0);
        if (conn->retry_edits && !(txn_flags & TXN_READ_ONLY)) txn_flags |= TXN_EDIT_ONLY;
        cn_status status = api_engine_begin(engine, txn_flags, &conn->cancel, &conn->txn);
        if (status == CN_OK && (txn_flags & TXN_EDIT_ONLY)) conn->retry_edits = false;
        if (status != CN_OK) base_error_set(&error, status, 0, "the transaction could not begin");
        conn->txn_read_only = (flags & CN_TXN_READ_ONLY) != 0;
        conn->snapshot_deadline_ns = snapshot_deadline(engine, conn->txn_read_only);
        conn->txn_seq++;
    }
    api_call_close(&call);
    return api_error_out(err, &error);
}

cn_status cn_commit(cn_conn handle, cn_commit_info *info, cn_error *err)
{
    struct base_error error;
    struct api_call call;
    uint32_t size = 0;
    base_error_set(&error, CN_OK, 0, nullptr);
    if (info != nullptr && api_out_begin(info, &size) != CN_OK) {
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "info has a struct_size below 4");
        return api_error_out(err, &error);
    }
    if (api_call_open(&call, handle.v, CN_KIND_CONN, &error) != CN_OK) return api_error_out(err, &error);
    struct api_conn *conn = call.conn;
    atomic_store_explicit(&conn->state, CN_PROGRESS_COMMITTING, memory_order_relaxed);
    if (conn->dead || conn->txn == nullptr) {
        base_error_set(&error, CN_ERR_MISUSE, 0,
                       conn->dead ? "the connection's commit outcome is unknown: disconnect"
                                  : "no transaction is open on this connection");
    } else {
        struct cn_commit_info filled = {0};
        cn_status status = conn_txn_end(call.runtime, conn, true, &filled);
        if (status != CN_OK) (void)commit_error(&error, status, conn->txn != nullptr, filled.token);
        if (status == CN_COMMIT_UNKNOWN) conn->dead = true;
        if (info != nullptr && (status == CN_OK || status == CN_COMMIT_UNKNOWN)) {
            filled.struct_size = sizeof filled;
            if (size > sizeof filled) size = sizeof filled;
            memcpy((uint8_t *)info + sizeof size, (const uint8_t *)&filled + sizeof size, size - sizeof size);
        }
    }
    api_call_close(&call);
    return api_error_out(err, &error);
}

cn_status cn_rollback(cn_conn handle)
{
    struct api_call call;
    CN_TRY(api_call_open(&call, handle.v, CN_KIND_CONN, nullptr));
    cn_status status = CN_OK;
    if (call.conn->txn != nullptr) status = conn_txn_end(call.runtime, call.conn, false, nullptr);
    api_call_close(&call);
    return status;
}

void api_conn_txn_drop(struct api_runtime *runtime, struct api_conn *conn)
{
    if (conn->txn != nullptr) (void)conn_txn_end(runtime, conn, false, nullptr);
}
