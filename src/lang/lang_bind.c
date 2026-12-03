/* The scope table, name records, integer literals, compile errors with suggestions, and the error-table lookup. */
#include "exec.h"
#include "lang.h"
#include "store.h"

enum : uint32_t { NAME_INLINE_MAX = 1000, SUGGEST_MAX_CPS = 64, INDEX_MIN = 64 };
#define SLOT_TOMBSTONE ((uint64_t)1) /* no arena reference is below PLAN_PAGE_HDR */

/* 48 bytes in arena pages: the name record, the entry pushed before it, the entry of the same name it shadows. */
struct bind_entry {
    plan_ref name;
    plan_ref below;
    plan_ref shadow;
    uint64_t declared_at;
    uint64_t ordinal;
    uint8_t kind;
    uint8_t nullable;
    uint8_t pad[6]; // cppcheck-suppress unusedStructMember ; keeps the entry at 48 bytes
};

static cn_status name_read(struct plan_arena *arena, plan_ref record, struct plan_name *out)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, record, &ptr));
    memcpy(out, ptr, sizeof *out);
    plan_arena_unpin(arena, record);
    return CN_OK;
}

static cn_status entry_read(struct plan_arena *arena, plan_ref ref, struct bind_entry *out)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    memcpy(out, ptr, sizeof *out);
    plan_arena_unpin(arena, ref);
    return CN_OK;
}

static cn_status name_hash(struct binder *binder, plan_ref bytes, uint64_t len, uint64_t *hash)
{
    base_siphash hasher;
    base_siphash_init(&hasher, binder->key, 1, 3, false);
    if (len != 0) {
        void *ptr = nullptr;
        CN_TRY(plan_arena_pin(binder->arena, bytes, &ptr));
        base_siphash_update(&hasher, ptr, len);
        plan_arena_unpin(binder->arena, bytes);
    }
    *hash = base_siphash_final(&hasher, nullptr);
    return CN_OK;
}

static cn_status bytes_equal(struct plan_arena *arena, plan_ref lhs, plan_ref rhs, uint64_t len, bool *equal)
{
    *equal = true;
    if (len == 0 || lhs == rhs) return CN_OK;
    void *lhs_ptr = nullptr, *rhs_ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, lhs, &lhs_ptr));
    cn_status status = plan_arena_pin(arena, rhs, &rhs_ptr);
    if (status == CN_OK) {
        *equal = memcmp(lhs_ptr, rhs_ptr, len) == 0;
        plan_arena_unpin(arena, rhs);
    }
    plan_arena_unpin(arena, lhs);
    return status;
}

cn_status bind_open(struct binder *binder, struct plan_arena *arena, struct run_ctx *ctx, const uint8_t key[16])
{
    memset(binder, 0, sizeof *binder);
    binder->arena = arena;
    binder->ctx = ctx;
    memcpy(binder->key, key, sizeof binder->key);
    binder->capacity = INDEX_MIN;
    CN_TRY(pc_array_open(&binder->index, ctx, sizeof(uint64_t), INDEX_MIN));
    cn_status status = pc_stack_open(&binder->scopes, ctx, sizeof(uint64_t));
    if (status != CN_OK) pc_array_close(&binder->index);
    return status;
}

void bind_close(struct binder *binder)
{
    pc_array_close(&binder->index);
    pc_stack_close(&binder->scopes);
    binder->capacity = 0;
}

cn_status bind_name_new(struct binder *binder, const uint8_t *bytes, uint64_t len, plan_ref *out)
{
    if (len > NAME_INLINE_MAX)
        return base_error_set(binder->ctx->error, CN_ERR_UNSUPPORTED, 0, "names longer than 1,000 bytes");
    struct plan_name name = {.len = len};
    void *ptr = nullptr;
    if (len != 0) {
        CN_TRY(plan_arena_alloc(binder->arena, (uint32_t)len, &name.bytes));
        CN_TRY(plan_arena_pin(binder->arena, name.bytes, &ptr));
        memcpy(ptr, bytes, len);
        plan_arena_unpin(binder->arena, name.bytes);
    }
    CN_TRY(plan_arena_alloc(binder->arena, sizeof name, out));
    CN_TRY(plan_arena_pin(binder->arena, *out, &ptr));
    memcpy(ptr, &name, sizeof name);
    plan_arena_unpin(binder->arena, *out);
    return CN_OK;
}

/* The index slot holding the newest entry of the name, or the free slot where it would go. */
static cn_status slot_find(struct binder *binder, plan_ref bytes, uint64_t len, uint64_t *slot, plan_ref *entry)
{
    uint64_t hash = 0, mask = binder->capacity - 1, free_slot = UINT64_MAX;
    CN_TRY(name_hash(binder, bytes, len, &hash));
    for (uint64_t i = hash & mask;; i = (i + 1) & mask) {
        uint64_t ref = 0;
        CN_TRY(pc_array_get(&binder->index, i, &ref));
        if (ref == SLOT_TOMBSTONE) {
            if (free_slot == UINT64_MAX) free_slot = i;
            continue;
        }
        if (ref == 0) {
            *slot = free_slot == UINT64_MAX ? i : free_slot;
            *entry = 0;
            return CN_OK;
        }
        struct bind_entry cand;
        struct plan_name name;
        bool equal = false;
        CN_TRY(entry_read(binder->arena, ref, &cand));
        CN_TRY(name_read(binder->arena, cand.name, &name));
        if (name.len == len) CN_TRY(bytes_equal(binder->arena, name.bytes, bytes, len, &equal));
        if (equal) {
            *slot = i;
            *entry = ref;
            return CN_OK;
        }
    }
}

/* Doubles the index and drops its tombstones. */
static cn_status index_grow(struct binder *binder)
{
    struct pc_array old = binder->index;
    uint64_t old_capacity = binder->capacity;
    struct pc_array grown;
    CN_TRY(pc_array_open(&grown, binder->ctx, sizeof(uint64_t), old_capacity * 2));
    binder->index = grown;
    binder->capacity = old_capacity * 2;
    binder->occupied = 0;
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < old_capacity && status == CN_OK; i++) {
        uint64_t ref = 0, slot = 0;
        plan_ref found = 0;
        struct bind_entry entry;
        struct plan_name name;
        status = pc_array_get(&old, i, &ref);
        if (status != CN_OK || ref == 0 || ref == SLOT_TOMBSTONE) continue;
        status = entry_read(binder->arena, ref, &entry);
        if (status == CN_OK) status = name_read(binder->arena, entry.name, &name);
        if (status == CN_OK) status = slot_find(binder, name.bytes, name.len, &slot, &found);
        if (status == CN_OK) status = pc_array_set(&binder->index, slot, &ref);
        binder->occupied++;
    }
    if (status != CN_OK) {
        pc_array_close(&binder->index);
        binder->index = old;
        binder->capacity = old_capacity;
        return status;
    }
    pc_array_close(&old);
    return CN_OK;
}

cn_status bind_scope_push(struct binder *binder)
{
    return pc_stack_push(&binder->scopes, &binder->entries);
}

cn_status bind_scope_pop(struct binder *binder)
{
    uint64_t mark = 0;
    CN_TRY(pc_stack_pop(&binder->scopes, &mark));
    while (binder->entries > mark) {
        struct bind_entry entry;
        struct plan_name name;
        uint64_t slot = 0;
        plan_ref found = 0;
        CN_TRY(entry_read(binder->arena, binder->top, &entry));
        CN_TRY(name_read(binder->arena, entry.name, &name));
        CN_TRY(slot_find(binder, name.bytes, name.len, &slot, &found));
        CN_ASSERT(found == binder->top);
        uint64_t restored = entry.shadow != 0 ? entry.shadow : SLOT_TOMBSTONE;
        CN_TRY(pc_array_set(&binder->index, slot, &restored));
        binder->top = entry.below;
        binder->entries--;
    }
    return CN_OK;
}

static void sym_fill(struct bind_sym *out, plan_ref ref, const struct bind_entry *entry)
{
    *out = (struct bind_sym){.entry = ref,
                             .name = entry->name,
                             .kind = entry->kind,
                             .bound = true,
                             .nullable = entry->nullable != 0,
                             .declared_at = entry->declared_at};
}

static cn_status semantic_error(struct binder *binder, uint32_t detail, plan_ref name_record, const char *message)
{
    struct plan_name name;
    CN_TRY(name_read(binder->arena, name_record, &name));
    (void)base_error_set(binder->ctx->error, CN_ERR_SEMANTIC, detail, message);
    if (binder->ctx->error != nullptr) {
        binder->ctx->error->phase = CN_PHASE_COMPILE;
        void *ptr = nullptr;
        if (name.len != 0) CN_TRY(plan_arena_pin(binder->arena, name.bytes, &ptr));
        base_error_set_diag(binder->ctx->error, CN_DIAG_OTHER, (cn_slice){ptr, name.len});
        if (name.len != 0) plan_arena_unpin(binder->arena, name.bytes);
    }
    return CN_ERR_SEMANTIC;
}

cn_status bind_resolve(struct binder *binder, const struct lang_name *name, uint8_t want_kind, struct bind_sym *out)
{
    CN_ASSERT(!name->is_lob);
    uint64_t slot = 0;
    plan_ref ref = 0;
    *out = (struct bind_sym){0};
    CN_TRY(slot_find(binder, name->u.inline_bytes, name->len, &slot, &ref));
    if (ref == 0) return CN_OK;
    struct bind_entry entry;
    CN_TRY(entry_read(binder->arena, ref, &entry));
    sym_fill(out, ref, &entry);
    if (want_kind != BIND_KIND_ANY && entry.kind != want_kind)
        return semantic_error(binder, LANG_DETAIL_VARIABLE_TYPE_CONFLICT, entry.name,
                              "variable already bound with another type");
    return CN_OK;
}

cn_status bind_declare(struct binder *binder, plan_ref name_record, uint8_t kind, struct bind_sym *out)
{
    struct plan_name name;
    uint64_t slot = 0, mark = 0;
    plan_ref ref = 0;
    CN_TRY(name_read(binder->arena, name_record, &name));
    CN_TRY(slot_find(binder, name.bytes, name.len, &slot, &ref));
    cn_status status = pc_stack_pop(&binder->scopes, &mark);
    if (status == CN_OK)
        CN_TRY(pc_stack_push(&binder->scopes, &mark));
    else if (status != CN_EOF)
        return status;
    if (ref != 0) {
        struct bind_entry entry;
        CN_TRY(entry_read(binder->arena, ref, &entry));
        if (entry.ordinal >= mark) {
            if (entry.kind != kind)
                return semantic_error(binder, LANG_DETAIL_VARIABLE_ALREADY_BOUND, name_record,
                                      "variable already bound");
            sym_fill(out, ref, &entry);
            return CN_OK;
        }
    }
    if ((binder->occupied + 1) * 4 > binder->capacity * 3) {
        CN_TRY(index_grow(binder));
        CN_TRY(slot_find(binder, name.bytes, name.len, &slot, &ref));
    }
    struct bind_entry new_entry = {.name = name_record,
                                   .below = binder->top,
                                   .shadow = ref,
                                   .declared_at = binder->clause,
                                   .ordinal = binder->entries,
                                   .kind = kind};
    plan_ref entry = 0;
    void *ptr = nullptr;
    CN_TRY(plan_arena_alloc(binder->arena, sizeof new_entry, &entry));
    CN_TRY(plan_arena_pin(binder->arena, entry, &ptr));
    memcpy(ptr, &new_entry, sizeof new_entry);
    plan_arena_unpin(binder->arena, entry);
    uint64_t previous = 0;
    CN_TRY(pc_array_get(&binder->index, slot, &previous));
    CN_TRY(pc_array_set(&binder->index, slot, &entry));
    if (previous == 0) binder->occupied++;
    binder->top = entry;
    binder->entries++;
    *out = (struct bind_sym){.entry = entry, .name = name_record, .kind = kind, .declared_at = binder->clause};
    return CN_OK;
}

cn_status bind_func_lookup(struct binder *binder, cn_lang lang, const struct lang_name *name, uint32_t argc,
                           const struct func_entry **out, uint32_t *id)
{
    CN_ASSERT(binder->funcs != nullptr && !name->is_lob);
    const uint8_t *bytes = nullptr;
    void *ptr = nullptr;
    if (name->len != 0) {
        CN_TRY(plan_arena_pin(binder->arena, name->u.inline_bytes, &ptr));
        bytes = ptr;
    }
    cn_status status = exec_func_find(binder->funcs, (uint32_t)lang, (cn_slice){bytes, name->len}, argc, out);
    if (ptr != nullptr) plan_arena_unpin(binder->arena, name->u.inline_bytes);
    if (status == CN_OK) *id = exec_func_id(binder->funcs, *out);
    return status;
}

/* Folded code points of the first bytes of a name; false when it has more than SUGGEST_MAX_CPS. */
static bool fold_cps(const uint8_t *bytes, uint64_t len, uint32_t *cps, uint32_t *n)
{
    *n = 0;
    for (uint64_t at = 0; at < len;) {
        uint32_t code_point = 0;
        size_t step = base_utf8_next(bytes + at, (size_t)(len - at), &code_point);
        if (step == 0 || *n == SUGGEST_MAX_CPS) return false;
        cps[(*n)++] = base_ucd_fold(code_point);
        at += step;
    }
    return true;
}

/* Optimal string alignment distance, or limit + 1 when it is above limit; rows of the band only. */
static uint32_t osa_distance(const uint32_t *lhs, uint32_t n, const uint32_t *rhs, uint32_t rhs_len, uint32_t limit)
{
    if ((n > rhs_len ? n - rhs_len : rhs_len - n) > limit) return limit + 1;
    uint8_t rows[3][SUGGEST_MAX_CPS + 1];
    for (uint32_t j = 0; j <= rhs_len; j++) rows[0][j] = (uint8_t)(j > limit ? limit + 1 : j);
    for (uint32_t i = 1; i <= n; i++) {
        uint8_t *cur = rows[i % 3];
        const uint8_t *prev = rows[(i - 1) % 3], *prev2 = rows[(i + 1) % 3];
        uint32_t best = limit + 1;
        cur[0] = (uint8_t)(i > limit ? limit + 1 : i);
        for (uint32_t j = 1; j <= rhs_len; j++) {
            uint32_t dist = limit + 1;
            if (j + limit >= i && j <= i + limit) {
                uint32_t cost = lhs[i - 1] == rhs[j - 1] ? 0 : 1;
                dist = prev[j - 1] + cost;
                if ((uint32_t)prev[j] + 1 < dist) dist = prev[j] + 1u;
                if ((uint32_t)cur[j - 1] + 1 < dist) dist = cur[j - 1] + 1u;
                if (i > 1 && j > 1 && lhs[i - 1] == rhs[j - 2] && lhs[i - 2] == rhs[j - 1] &&
                    (uint32_t)prev2[j - 2] + 1 < dist)
                    dist = prev2[j - 2] + 1u;
            }
            cur[j] = (uint8_t)(dist > limit ? limit + 1 : dist);
            if (cur[j] < best) best = cur[j];
        }
        if (best > limit) return limit + 1;
    }
    return rows[n % 3][rhs_len];
}

struct suggestion {
    uint32_t distance;
    uint32_t len;
    uint8_t bytes[BASE_DIAG_NAME_BYTES];
};

/* Keeps the three closest names, ties in byte order. */
static void suggestion_offer(struct suggestion *best, uint32_t *count, uint32_t distance, const uint8_t *bytes,
                             uint32_t len)
{
    struct suggestion cand = {.distance = distance, .len = len};
    memcpy(cand.bytes, bytes, len);
    uint32_t pos = *count;
    while (pos > 0) {
        const struct suggestion *sugg = &best[pos - 1];
        int order = memcmp(sugg->bytes, cand.bytes, sugg->len < len ? sugg->len : len);
        bool before =
            sugg->distance < distance || (sugg->distance == distance && (order < 0 || (order == 0 && sugg->len < len)));
        if (before) break;
        pos--;
    }
    if (pos >= BASE_DIAG_SUGGESTIONS) return;
    uint32_t last = *count < BASE_DIAG_SUGGESTIONS ? *count : BASE_DIAG_SUGGESTIONS - 1;
    for (uint32_t i = last; i > pos; i--) best[i] = best[i - 1];
    best[pos] = cand;
    if (*count < BASE_DIAG_SUGGESTIONS) (*count)++;
}

/* Names in scope within an edit distance of the misspelled one: 1 up to 3 code points, 2 up to 6, else 3. */
static cn_status suggest(struct binder *binder, const uint8_t *wrong, uint64_t wrong_len)
{
    uint32_t wrong_cps[SUGGEST_MAX_CPS], cand_cps[SUGGEST_MAX_CPS], n = 0, cand_len = 0, count = 0;
    if (!fold_cps(wrong, wrong_len, wrong_cps, &n)) return CN_OK;
    uint32_t limit = n <= 3 ? 1 : n <= 6 ? 2 : 3;
    struct suggestion best[BASE_DIAG_SUGGESTIONS];
    for (plan_ref ref = binder->top; ref != 0;) {
        struct bind_entry entry;
        struct plan_name name;
        CN_TRY(entry_read(binder->arena, ref, &entry));
        CN_TRY(name_read(binder->arena, entry.name, &name));
        uint64_t slot = 0;
        plan_ref visible = 0;
        CN_TRY(slot_find(binder, name.bytes, name.len, &slot, &visible));
        // A shadowed entry repeats a visible name; only the visible one is offered.
        if (visible == ref && name.len <= BASE_DIAG_NAME_BYTES && name.len != 0) {
            void *ptr = nullptr;
            CN_TRY(plan_arena_pin(binder->arena, name.bytes, &ptr));
            if (fold_cps(ptr, name.len, cand_cps, &cand_len)) {
                uint32_t dist = osa_distance(wrong_cps, n, cand_cps, cand_len, limit);
                // A name equal once folded is offered first; only the same bytes are not.
                bool same = name.len == wrong_len && memcmp(ptr, wrong, wrong_len) == 0;
                if (dist <= limit && !same) suggestion_offer(best, &count, dist, ptr, (uint32_t)name.len);
            }
            plan_arena_unpin(binder->arena, name.bytes);
        }
        ref = entry.below;
    }
    for (uint32_t i = 0; i < count; i++) base_error_suggest(binder->ctx->error, (cn_slice){best[i].bytes, best[i].len});
    return CN_OK;
}

cn_status bind_error(struct binder *binder, uint32_t code, uint32_t detail, uint8_t kind, uint64_t pos,
                     const struct lang_name *name)
{
    struct base_error *error = binder->ctx->error;
    (void)base_error_set(error, code, detail, "");
    if (error == nullptr) return code;
    error->position = pos;
    error->phase = CN_PHASE_COMPILE;
    if (name == nullptr || name->is_lob) {
        base_error_set_diag(error, kind, (cn_slice){nullptr, 0});
        return code;
    }
    void *ptr = nullptr;
    if (name->len != 0) CN_TRY(plan_arena_pin(binder->arena, name->u.inline_bytes, &ptr));
    base_error_set_diag(error, kind, (cn_slice){ptr, name->len});
    uint8_t wrong[BASE_DIAG_NAME_BYTES];
    uint64_t wrong_len = name->len;
    if (wrong_len <= sizeof wrong && wrong_len != 0) memcpy(wrong, ptr, wrong_len);
    if (name->len != 0) plan_arena_unpin(binder->arena, name->u.inline_bytes);
    if (wrong_len <= sizeof wrong) CN_TRY(suggest(binder, wrong, wrong_len));
    return code;
}

static cn_status overflow(struct lang_scanner *scan, const struct lang_token *token)
{
    uint64_t raw = token->offset;
    CN_TRY(lang_scan_raw_pos(scan, token->offset, &raw));
    struct base_error *error = scan->ctx->error;
    (void)base_error_set(error, CN_ERR_SYNTAX, LANG_DETAIL_INTEGER_OVERFLOW, "integer literal out of range");
    if (error != nullptr) {
        error->position = raw;
        error->phase = CN_PHASE_COMPILE;
        base_error_set_diag(error, CN_DIAG_SYNTAX, (cn_slice){nullptr, 0});
    }
    return CN_ERR_SYNTAX;
}

cn_status bind_integer(struct lang_scanner *scan, const struct lang_token *token, bool negative, int64_t *out)
{
    CN_ASSERT(token->kind == LANG_TOK_INTEGER);
    uint64_t radix = 10, pos = token->offset, end = token->offset + token->len, magnitude = 0;
    uint64_t max = negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    uint8_t buf[64];
    uint32_t n = 0;
    CN_TRY(lang_scan_read(scan, pos, buf, 2, &n));
    if ((token->flags & LANG_NUM_HEX) != 0) {
        radix = 16;
        pos += 2;
    } else if ((token->flags & LANG_NUM_OCTAL) != 0) {
        radix = 8;
        pos += n == 2 && (buf[1] == 'o' || buf[1] == 'O') ? 2 : 1;
    }
    if ((token->flags & LANG_NUM_SUFFIX) != 0) end--;
    while (pos < end) {
        uint64_t left = end - pos;
        CN_TRY(lang_scan_read(scan, pos, buf, left < sizeof buf ? (uint32_t)left : (uint32_t)sizeof buf, &n));
        CN_ASSERT(n > 0);
        for (uint32_t i = 0; i < n; i++) {
            if (buf[i] == '_') continue;
            uint64_t digit = buf[i] <= '9' ? (uint64_t)(buf[i] - '0') : (uint64_t)((buf[i] | 0x20) - 'a' + 10);
            if (ckd_mul(&magnitude, magnitude, radix) || ckd_add(&magnitude, magnitude, digit) || magnitude > max)
                return overflow(scan, token);
        }
        pos += n;
    }
    *out = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude;
    return CN_OK;
}

const struct lang_error_map *lang_error_find(const struct lang_frontend *frontend, uint32_t detail, const char *func)
{
    for (int pass = 0; pass < 2; pass++) {
        const char *key = pass == 0 ? func : "";
        if (key == nullptr) continue;
        uint32_t low = 0, high = frontend->error_count;
        while (low < high) {
            uint32_t mid = low + (high - low) / 2;
            const struct lang_error_map *row = &frontend->errors[mid];
            int order = row->detail != detail ? (row->detail < detail ? -1 : 1) : strcmp(row->func, key);
            if (order == 0) return row;
            if (order < 0)
                low = mid + 1;
            else
                high = mid;
        }
    }
    return nullptr;
}

cn_status bind_procedure_node(struct binder *binder, const struct func_entry *entry, uint32_t func, plan_ref args,
                              plan_ref yields, uint64_t graph, plan_ref *out)
{
    struct plan_arena *arena = binder->arena;
    const struct exec_op_decl *decl = exec_op_decl_get(entry->op_kind);
    if (entry->kind != FUNC_PROCEDURE_OPERATOR || decl == nullptr)
        return base_error_set(binder->ctx->error, CN_ERR_INTERNAL, 0, "the procedure runs as no operator");
    bool write = (decl->flags & EXEC_OP_WRITES) != 0 || entry->side_effect == FUNC_FX_WRITES;
    plan_ref params = 0;
    void *bytes = nullptr;
    CN_TRY(plan_arena_alloc(arena, sizeof(struct plan_procedure_call), &params));
    CN_TRY(plan_arena_pin(arena, params, &bytes));
    *(struct plan_procedure_call *)bytes = (struct plan_procedure_call){
        .func = func, .mode = entry->side_effect, .args = args, .yields = yields, .graph = graph};
    plan_arena_unpin(arena, params);
    CN_TRY(plan_node_new(arena, entry->op_kind, out));
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(arena, *out, &node));
    node->params = params;
    plan_node_unpin(arena, *out);
    // A declared set lives outside any arena, so it has no overflow list.
    CN_ASSERT(decl->effects.overflow == 0);
    for (uint32_t i = 0; i < 2; i++) {
        const struct plan_effect *effect = &decl->effects.inline_entries[i];
        if (effect->kind != 0) CN_TRY(plan_effect_add(arena, *out, write, effect->kind, effect->id));
    }
    return plan_effect_add(arena, *out, write, PLAN_EFFECT_GRAPH, graph);
}

enum : uint64_t { DEFAULT_GRAPH_INSTANCE = 1 }; /* store.h reserves instance 1 for the graph named "default" */

cn_status lang_bound_graph(struct lang_compile *compile, uint64_t *graph)
{
    uint64_t catalog_id = 0;
    *graph = DEFAULT_GRAPH_INSTANCE;
    if (compile->ctx->txn == nullptr) return CN_OK;
    cn_status status = store_graph_default(compile->ctx->txn, graph, &catalog_id);
    if (status == CN_ERR_ENTITY_NOT_FOUND) *graph = DEFAULT_GRAPH_INSTANCE;
    return status == CN_ERR_ENTITY_NOT_FOUND ? CN_OK : status;
}
