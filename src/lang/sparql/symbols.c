/* The SPARQL symbol table: variables, blank node labels and prefixes, found by SipHash in an open-addressing index
 * with a full compare, and the log that tracks which variables are in scope. */
#include "sparql_internal.h"

#include <string.h>

enum : uint64_t { SYMS_FIRST_CAPACITY = 64 };

cn_status sparql_syms_open(struct sparql_syms *syms, struct plan_arena *arena, struct run_ctx *ctx,
                           const uint8_t key[16])
{
    *syms = (struct sparql_syms){.arena = arena, .ctx = ctx, .capacity = SYMS_FIRST_CAPACITY};
    memcpy(syms->key, key, sizeof syms->key);
    CN_TRY(pc_array_open(&syms->slots, ctx, sizeof(plan_ref), SYMS_FIRST_CAPACITY));
    syms->slots_open = true;
    CN_TRY(pc_array_open(&syms->log, ctx, sizeof(struct sparql_log_entry), 0));
    syms->log_open = true;
    return CN_OK;
}

void sparql_syms_close(struct sparql_syms *syms)
{
    if (syms->slots_open) pc_array_close(&syms->slots);
    if (syms->log_open) pc_array_close(&syms->log);
    syms->slots_open = syms->log_open = false;
}

static uint64_t name_hash(const struct sparql_syms *syms, uint8_t space, const uint8_t *name, uint32_t len)
{
    base_siphash state;
    base_siphash_init(&state, syms->key, 1, 3, false);
    base_siphash_update(&state, &space, 1);
    base_siphash_update(&state, name, len);
    return base_siphash_final(&state, nullptr);
}

/* Moves every symbol into an index twice as large. */
static cn_status grow(struct sparql_syms *syms)
{
    struct pc_array bigger;
    uint64_t capacity = syms->capacity * 2, mask = capacity - 1;
    CN_TRY(pc_array_open(&bigger, syms->ctx, sizeof(plan_ref), capacity));
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < syms->capacity && status == CN_OK; i++) {
        plan_ref ref = 0;
        status = pc_array_get(&syms->slots, i, &ref);
        if (status != CN_OK || ref == 0) continue;
        struct sparql_sym *sym = nullptr;
        status = plan_arena_pin(syms->arena, ref, (void **)&sym);
        if (status != CN_OK) break;
        uint64_t slot = sym->hash & mask;
        plan_arena_unpin(syms->arena, ref);
        for (plan_ref taken = 1; status == CN_OK; slot = (slot + 1) & mask) {
            status = pc_array_get(&bigger, slot, &taken);
            if (status == CN_OK && taken == 0) {
                status = pc_array_set(&bigger, slot, &ref);
                break;
            }
        }
    }
    if (status != CN_OK) {
        pc_array_close(&bigger);
        return status;
    }
    pc_array_close(&syms->slots);
    syms->slots = bigger;
    syms->capacity = capacity;
    return CN_OK;
}

cn_status sparql_sym_get(struct sparql_syms *syms, uint8_t space, const uint8_t *name, uint32_t len, plan_ref *out)
{
    *out = 0;
    if (len > SPARQL_NAME_MAX)
        return base_error_set(syms->ctx->error, CN_ERR_UNSUPPORTED, 0, "names longer than 1,000 bytes");
    if ((syms->used + 1) * 4 > syms->capacity * 3) CN_TRY(grow(syms));
    uint64_t hash = name_hash(syms, space, name, len), mask = syms->capacity - 1;
    for (uint64_t slot = hash & mask;; slot = (slot + 1) & mask) {
        plan_ref ref = 0;
        CN_TRY(pc_array_get(&syms->slots, slot, &ref));
        if (ref == 0) {
            CN_TRY(plan_arena_alloc(syms->arena, (uint32_t)(sizeof(struct sparql_sym) + len), &ref));
            struct sparql_sym *sym = nullptr;
            CN_TRY(plan_arena_pin(syms->arena, ref, (void **)&sym));
            sym->hash = hash;
            sym->len = len;
            sym->space = space;
            memcpy(sym + 1, name, len);
            plan_arena_unpin(syms->arena, ref);
            CN_TRY(pc_array_set(&syms->slots, slot, &ref));
            syms->used++;
            *out = ref;
            return CN_OK;
        }
        struct sparql_sym *sym = nullptr;
        CN_TRY(plan_arena_pin(syms->arena, ref, (void **)&sym));
        bool same = sym->hash == hash && sym->space == space && sym->len == len && memcmp(sym + 1, name, len) == 0;
        plan_arena_unpin(syms->arena, ref);
        if (same) {
            *out = ref;
            return CN_OK;
        }
    }
}

cn_status sparql_var_add(struct sparql_syms *syms, plan_ref var)
{
    struct sparql_sym *sym = nullptr;
    CN_TRY(plan_arena_pin(syms->arena, var, (void **)&sym));
    struct sparql_log_entry entry = {.sym = var, .prev = sym->last};
    cn_status status = pc_array_set(&syms->log, syms->log_len, &entry);
    if (status == CN_OK) sym->last = ++syms->log_len;
    plan_arena_unpin(syms->arena, var);
    return status;
}

cn_status sparql_var_truncate(struct sparql_syms *syms, uint64_t mark)
{
    while (syms->log_len > mark) {
        struct sparql_log_entry entry;
        CN_TRY(pc_array_get(&syms->log, syms->log_len - 1, &entry));
        struct sparql_sym *sym = nullptr;
        CN_TRY(plan_arena_pin(syms->arena, entry.sym, (void **)&sym));
        sym->last = entry.prev;
        plan_arena_unpin(syms->arena, entry.sym);
        syms->log_len--;
    }
    return CN_OK;
}
