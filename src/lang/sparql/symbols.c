/* The SPARQL symbol table: variables, blank node labels and prefixes, found by SipHash in an open-addressing index
 * with a full compare, and the log that tracks which variables are in scope. */
#include "sparql_internal.h"

#include "bt.h"
#include "exec.h"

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

static cn_status name_hash(const struct sparql_syms *syms, uint8_t space, const struct base_src *name, uint64_t *hash)
{
    base_siphash state;
    base_siphash_init(&state, syms->key, 1, 3, false);
    base_siphash_update(&state, &space, 1);
    uint8_t piece[256];
    for (uint64_t off = 0; off < name->len;) {
        uint32_t n = 0;
        CN_TRY(name->read_at(name, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_INTERNAL;
        base_siphash_update(&state, piece, n);
        off += n;
    }
    *hash = base_siphash_final(&state, nullptr);
    return CN_OK;
}

static cn_status sym_header(struct sparql_syms *syms, plan_ref ref, struct sparql_sym *out)
{
    struct sparql_sym *sym = nullptr;
    CN_TRY(plan_arena_pin(syms->arena, ref, (void **)&sym));
    *out = *sym;
    plan_arena_unpin(syms->arena, ref);
    return CN_OK;
}

static cn_status text_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct sparql_text *text = src->ctx;
    const uint32_t want = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    return lang_scan_read(text->scanner, text->offset + off, dst, want, n);
}

struct base_src sparql_text_src(struct sparql_text *text, uint64_t len)
{
    return (struct base_src){.len = len, .read_at = text_read_at, .ctx = text};
}

static cn_status sym_read_at(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct sparql_sym_text *text = src->ctx;
    return sparql_sym_read(text->syms, text->sym, off, dst, cap, n);
}

struct base_src sparql_sym_src(struct sparql_sym_text *text, uint64_t len)
{
    return (struct base_src){.len = len, .read_at = sym_read_at, .ctx = text};
}

cn_status sparql_trim_prefix(struct base_src *name)
{
    uint8_t piece[256];
    for (uint64_t off = 0; off < name->len;) {
        uint32_t n = 0;
        CN_TRY(name->read_at(name, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_INTERNAL;
        const uint8_t *colon = memchr(piece, ':', n);
        if (colon != nullptr) {
            name->len = off + (uint64_t)(colon - piece);
            return CN_OK;
        }
        off += n;
    }
    return CN_OK;
}

/* The bytes of a long name in a temp large value: a LEB128 length, then the bytes, as lang binds its names. */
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

cn_status sparql_sym_read(struct sparql_syms *syms, plan_ref ref, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct sparql_sym sym;
    CN_TRY(sym_header(syms, ref, &sym));
    if (off > sym.len) return CN_ERR_ARGUMENT;
    *n = sym.len - off < cap ? (uint32_t)(sym.len - off) : cap;
    if (*n == 0) return CN_OK;
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(syms->arena, ref, &ptr));
    if (!sym.is_lob) {
        memcpy(dst, (uint8_t *)ptr + sizeof sym + off, *n);
        plan_arena_unpin(syms->arena, ref);
        return CN_OK;
    }
    lob_loc loc;
    memcpy(&loc, (uint8_t *)ptr + sizeof sym, sizeof loc);
    plan_arena_unpin(syms->arena, ref);
    const uint64_t skip = base_leb128_size(sym.len);
    for (uint32_t got = 0; got < *n;) {
        uint32_t part = 0;
        CN_TRY(lob_read(syms->ctx->pool, nullptr, &loc, skip + off + got, dst + got, *n - got, &part));
        if (part == 0) return CN_ERR_CORRUPT_TEMP;
        got += part;
    }
    return CN_OK;
}

/* Whether the symbol at ref has this hash, space and name; the name is compared piece by piece. */
static cn_status sym_matches(struct sparql_syms *syms, plan_ref ref, uint64_t hash, uint8_t space,
                             const struct base_src *name, bool *same)
{
    struct sparql_sym sym;
    CN_TRY(sym_header(syms, ref, &sym));
    *same = sym.hash == hash && sym.space == space && sym.len == name->len;
    uint8_t piece[256], stored[256];
    for (uint64_t off = 0; *same && off < name->len;) {
        uint32_t n = 0, m = 0;
        CN_TRY(name->read_at(name, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_INTERNAL;
        CN_TRY(sparql_sym_read(syms, ref, off, stored, n, &m));
        *same = m == n && memcmp(piece, stored, n) == 0;
        off += n;
    }
    return CN_OK;
}

static cn_status sym_new(struct sparql_syms *syms, uint8_t space, const struct base_src *name, uint64_t hash,
                         plan_ref *out)
{
    struct sparql_sym header = {.hash = hash, .len = name->len, .space = space};
    void *ptr = nullptr;
    if (name->len > SPARQL_NAME_MAX) {
        lob_loc loc;
        CN_TRY(lang_name_lob(syms->lobs, syms->ctx, name, &loc));
        header.is_lob = 1;
        CN_TRY(plan_arena_alloc(syms->arena, (uint32_t)(sizeof header + sizeof loc), out));
        CN_TRY(plan_arena_pin(syms->arena, *out, &ptr));
        memcpy(ptr, &header, sizeof header);
        memcpy((uint8_t *)ptr + sizeof header, &loc, sizeof loc);
        plan_arena_unpin(syms->arena, *out);
        return CN_OK;
    }
    uint8_t text[SPARQL_NAME_MAX];
    for (uint64_t off = 0; off < name->len;) {
        uint32_t n = 0;
        CN_TRY(name->read_at(name, off, text + off, (uint32_t)(name->len - off), &n));
        if (n == 0) return CN_ERR_INTERNAL;
        off += n;
    }
    CN_TRY(plan_arena_alloc(syms->arena, (uint32_t)(sizeof header + name->len), out));
    CN_TRY(plan_arena_pin(syms->arena, *out, &ptr));
    memcpy(ptr, &header, sizeof header);
    memcpy((uint8_t *)ptr + sizeof header, text, name->len);
    plan_arena_unpin(syms->arena, *out);
    return CN_OK;
}

cn_status sparql_sym_get_src(struct sparql_syms *syms, uint8_t space, const struct base_src *name, plan_ref *out)
{
    *out = 0;
    if ((syms->used + 1) * 4 > syms->capacity * 3) CN_TRY(grow(syms));
    uint64_t hash = 0, mask = syms->capacity - 1;
    CN_TRY(name_hash(syms, space, name, &hash));
    for (uint64_t slot = hash & mask;; slot = (slot + 1) & mask) {
        plan_ref ref = 0;
        CN_TRY(pc_array_get(&syms->slots, slot, &ref));
        if (ref == 0) {
            CN_TRY(sym_new(syms, space, name, hash, &ref));
            CN_TRY(pc_array_set(&syms->slots, slot, &ref));
            syms->used++;
            *out = ref;
            return CN_OK;
        }
        bool same = false;
        CN_TRY(sym_matches(syms, ref, hash, space, name, &same));
        if (same) {
            *out = ref;
            return CN_OK;
        }
    }
}

cn_status sparql_sym_get(struct sparql_syms *syms, uint8_t space, const uint8_t *name, uint32_t len, plan_ref *out)
{
    const cn_slice text = {name, len};
    const struct base_src src = base_src_slice(&text);
    return sparql_sym_get_src(syms, space, &src, out);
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
