#include "exec_internal.h"

#include "pc.h"

/* One counted value per first temp page. */
struct lob_count {
    uint32_t count;
    uint32_t flags;
    lob_loc loc;
};
static_assert(sizeof(struct lob_count) == 48);

enum : uint32_t {
    LOB_FOREIGN = UINT32_MAX,
    LOB_BODY = 1, /* an overflow body holding references of its own, given back at its drop */
    LOB_MADE = 2, /* one count is its maker's, an expression evaluation: exec_lobs_made_drop gives it back */
};

/* Held in one slab of the statement's account. made lists, in the order they were made, the first pages of the values
 * marked made that no sweep has settled yet; an entry whose value lost the mark is skipped. */
struct exec_lobs {
    struct run_ctx run;
    mem_slab slab;
    struct pc_array counts;
    struct pc_array made;
    uint64_t made_n;
    uint64_t live; /* values with a count above zero */
};
static_assert(sizeof(struct exec_lobs) <= MEM_SLAB_BYTES);

cn_status exec_lobs_open(struct exec_lobs **out, struct run_ctx *ctx)
{
    *out = nullptr;
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    struct exec_lobs *lobs = slab.ptr;
    memset(lobs, 0, sizeof *lobs);
    lobs->run = *ctx;
    lobs->slab = slab;
    cn_status status = pc_array_open(&lobs->counts, &lobs->run, sizeof(struct lob_count), 0);
    if (status == CN_OK) status = pc_array_open(&lobs->made, &lobs->run, sizeof(uint64_t), 0);
    if (status != CN_OK) {
        exec_lobs_close(lobs);
        return status;
    }
    *out = lobs;
    return CN_OK;
}

static uint64_t key_of(const lob_loc *loc)
{
    return loc->lob.root.page_id;
}

cn_status exec_lob_ref(struct exec_lobs *lobs, const lob_loc *loc)
{
    struct lob_count entry;
    CN_TRY(pc_array_get(&lobs->counts, key_of(loc), &entry));
    if (entry.count == LOB_FOREIGN) return CN_OK;
    if (entry.count >= LOB_FOREIGN - 1) return CN_ERR_INTERNAL;
    if (entry.count == 0) entry = (struct lob_count){.loc = *loc};
    entry.count++;
    CN_TRY(pc_array_set(&lobs->counts, key_of(loc), &entry));
    if (entry.count == 1) lobs->live++;
    return CN_OK;
}

void exec_lob_unref(struct exec_lobs *lobs, const lob_loc *loc)
{
    struct lob_count entry;
    if (pc_array_get(&lobs->counts, key_of(loc), &entry) != CN_OK || entry.count == 0 || entry.count == LOB_FOREIGN)
        return;
    if (--entry.count > 0) {
        // Whoever gives a count back may be the maker's owner, so no sweep gives that count back again.
        entry.flags &= ~LOB_MADE;
        (void)pc_array_set(&lobs->counts, key_of(loc), &entry); /* on failure the value waits for close */
        return;
    }
    if (pc_array_set(&lobs->counts, key_of(loc), &(struct lob_count){0}) != CN_OK) return;
    lobs->live--;
    if (entry.flags & LOB_BODY) exec_ov_body_drop(lobs, &lobs->run, &entry.loc);
    lob_drop_temp(&lobs->run, &entry.loc);
}

cn_status exec_lob_foreign(struct exec_lobs *lobs, const lob_loc *loc)
{
    struct lob_count entry;
    CN_TRY(pc_array_get(&lobs->counts, key_of(loc), &entry));
    if (entry.count == LOB_FOREIGN) return CN_OK;
    if (entry.count != 0) return CN_ERR_INTERNAL;
    entry = (struct lob_count){.count = LOB_FOREIGN, .loc = *loc};
    return pc_array_set(&lobs->counts, key_of(loc), &entry);
}

cn_status exec_lob_mark_body(struct exec_lobs *lobs, const lob_loc *loc)
{
    struct lob_count entry;
    CN_TRY(pc_array_get(&lobs->counts, key_of(loc), &entry));
    if (entry.count == 0) return CN_ERR_INTERNAL;
    entry.flags |= LOB_BODY;
    return pc_array_set(&lobs->counts, key_of(loc), &entry);
}

void exec_lob_made(struct exec_lobs *lobs, const lob_loc *loc)
{
    struct lob_count entry;
    if (pc_array_get(&lobs->counts, key_of(loc), &entry) != CN_OK || entry.count != 1) return;
    /* A value that cannot be listed or marked waits for close. */
    if (pc_array_set(&lobs->made, lobs->made_n, &(uint64_t){key_of(loc)}) != CN_OK) return;
    lobs->made_n++;
    entry.flags |= LOB_MADE;
    (void)pc_array_set(&lobs->counts, key_of(loc), &entry);
}

uint64_t exec_lobs_mark(const struct exec_lobs *lobs)
{
    return lobs == nullptr ? 0 : lobs->made_n;
}

void exec_lobs_made_drop(struct exec_lobs *lobs, uint64_t from, const val_ref *keep, uint32_t n_keep)
{
    if (lobs == nullptr || from >= lobs->made_n) return;
    uint64_t left = from;
    for (uint64_t i = from; i < lobs->made_n; i++) {
        uint64_t key = 0;
        struct lob_count entry = {0};
        if (pc_array_get(&lobs->made, i, &key) != CN_OK || pc_array_get(&lobs->counts, key, &entry) != CN_OK) continue;
        if (entry.count == 0 || entry.count == LOB_FOREIGN || (entry.flags & LOB_MADE) == 0) continue;
        bool kept = false;
        for (uint32_t k = 0; k < n_keep && !kept; k++) {
            const lob_loc *loc = (const lob_loc *)(const void *)keep[k].u.raw;
            kept = exec_lob_is_temp(&lobs->run, &keep[k]) && key_of(loc) == key;
        }
        if (!kept)
            exec_lob_unref(lobs, &entry.loc);
        else if (pc_array_set(&lobs->made, left, &key) == CN_OK) /* else it waits for close */
            left++;
    }
    lobs->made_n = left;
}

const struct run_ctx *exec_lobs_run(const struct exec_lobs *lobs)
{
    return &lobs->run;
}

uint64_t exec_lobs_live(const struct exec_lobs *lobs)
{
    return lobs->live;
}

void exec_lobs_close(struct exec_lobs *lobs)
{
    if (lobs == nullptr) return;
    /* The table is indexed by temp page, so its size is at most the statement's peak number of temp pages. */
    for (uint64_t key = 0, size = pc_array_size(&lobs->counts); key < size; key++) {
        struct lob_count entry = {0};
        if (pc_array_get(&lobs->counts, key, &entry) != CN_OK) continue;
        if (entry.count == 0 || entry.count == LOB_FOREIGN) continue;
        lob_drop_temp(&lobs->run, &entry.loc);
    }
    pc_array_close(&lobs->made);
    pc_array_close(&lobs->counts);
    mem_slab_put(lobs->run.runtime, lobs->run.account, lobs->slab);
}

bool exec_lob_is_temp(const struct run_ctx *run, const val_ref *value)
{
    const lob_loc *loc = (const lob_loc *)(const void *)value->u.raw;
    return value->tag == FMT_TAG_LOB_REF && run->temp != nullptr && loc->file == tmp_space_slot(run->temp);
}

cn_status exec_lob_own(struct exec_ctx *ctx, uint64_t made, val_ref *value)
{
    cn_status status = CN_OK;
    if (exec_lob_is_temp(&ctx->run, value))
        status = exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw);
    if (status != CN_OK) *value = (val_ref){.tag = FMT_TAG_NULL};
    exec_lobs_made_drop(ctx->lobs, made, nullptr, 0);
    return status;
}

/* A temp large value of tag holding head then body, counted once. */
static cn_status spill(struct exec_ctx *ctx, uint8_t tag, cn_slice head, cn_slice body, val_ref *out)
{
    struct lob_writer writer;
    struct lob_target target = {.ctx = &ctx->run};
    lob_loc loc;
    cn_status status = lob_write_begin(&writer, &target, tag);
    if (status == CN_OK && head.len > 0) status = lob_write(&writer, head);
    if (status == CN_OK) status = lob_write(&writer, body);
    if (status == CN_OK) status = lob_write_end(&writer, &loc);
    if (status != CN_OK) {
        lob_write_abort(&writer);
        return status;
    }
    status = exec_lob_ref(ctx->lobs, &loc);
    if (status != CN_OK) {
        lob_drop_temp(&ctx->run, &loc);
        return status;
    }
    *out = (val_ref){.tag = FMT_TAG_LOB_REF};
    memcpy(out->u.raw, &loc, sizeof loc);
    return CN_OK;
}

/* A large value holds the encoding after its tag; a string, bytes or IRI starts with its LEB128 length. */
cn_status exec_lob_spill(struct exec_ctx *ctx, const val_ref *value, val_ref *out)
{
    uint8_t len[10];
    base_wcursor cursor = {len, len + sizeof len};
    bool counted = value->tag == FMT_TAG_STRING || value->tag == FMT_TAG_BYTES || value->tag == FMT_TAG_IRI;
    if (counted && !base_wr_leb128(&cursor, value->u.s.len)) return CN_ERR_INTERNAL;
    return spill(ctx, value->tag, (cn_slice){len, (uint64_t)(cursor.p - len)}, value->u.s, out);
}

cn_status exec_lob_spill_raw(struct exec_ctx *ctx, cn_slice bytes, val_ref *out)
{
    return spill(ctx, FMT_TAG_BYTES, (cn_slice){nullptr, 0}, bytes, out);
}

cn_status exec_error(struct exec_ctx *ctx, cn_status code, uint32_t detail, const cn_slice *args, uint32_t n_args)
{
    struct base_error *err = ctx->run.error;
    base_error_set(err, code, detail, nullptr);
    size_t len = ctx->func.len < EXEC_FUNC_KEY_BYTES ? ctx->func.len : EXEC_FUNC_KEY_BYTES - 1;
    if (len > 0) memcpy(ctx->error_func, ctx->func.ptr, len);
    ctx->error_func[len] = 0;
    for (uint32_t i = 0; i < n_args && i < EXEC_ERROR_ARGS; i++) base_error_suggest(err, args[i]);
    return code;
}

bool exec_error_taken(struct exec_ctx *ctx, cn_status status)
{
    if (status != CN_ERR_ARGUMENT && status != CN_ERR_TYPE) return false;
    if (ctx->run.error != nullptr) *ctx->run.error = (struct base_error){0};
    return true;
}
