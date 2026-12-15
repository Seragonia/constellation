#include "exec_internal.h"

/* Bits by cn_lang: 1 openCypher, 2 GQL, up to 6 GraphQL. */
enum : uint32_t {
    ALL_LANGS = 0x7Eu,
    SPARQL_LANG = 1u << 5, /* its ABS and COALESCE have SPARQL's error rule, in exec_fn_sparql.c */
    CALL_LANGS = 1u << 1 | 1u << 2,
    NUMBERS = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT
};

static cn_status fn_abs(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    (void)n;
    if (args[0].tag == FMT_TAG_DURATION) {
        const val_ref zero = {.tag = FMT_TAG_DURATION};
        int8_t ord;
        uint8_t rel;
        CN_TRY(val_compare(args, &zero, VAL_CMP_CYPHER, ctx->vals, &ord, &rel));
        if (ord < 0) return fn_temporal_sub(ctx, &zero, args, out);
        *out = *args;
        return CN_OK;
    }
    if (args[0].tag == FMT_TAG_FLOAT) {
        *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = args[0].u.f < 0 ? -args[0].u.f : args[0].u.f};
        return CN_OK;
    }
    if (args[0].tag != FMT_TAG_INTEGER) return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE, nullptr, 0);
    if (args[0].u.i == INT64_MIN) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW, nullptr, 0);
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = args[0].u.i < 0 ? -args[0].u.i : args[0].u.i};
    return CN_OK;
}

static cn_status fn_coalesce(struct exec_ctx *, const val_ref *args, uint32_t n, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_NULL};
    for (uint32_t i = 0; i < n; i++)
        if (args[i].tag != FMT_TAG_NULL && args[i].tag != FMT_TAG_UNBOUND) {
            *out = args[i];
            break;
        }
    return CN_OK;
}

#define SCALAR(fname, fn, lo, hi, arg0, result, extra)                                                                 \
    {.name = (fname),                                                                                                  \
     .impl = (const void *)(uintptr_t)(fn), /* NOLINT(performance-no-int-to-ptr): a function pointer by contract */    \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = ALL_LANGS & ~SPARQL_LANG,                                                                                \
     .arg_types = {(arg0)},                                                                                            \
     .result_types = (result),                                                                                         \
     .argc_min = (lo),                                                                                                 \
     .argc_max = (hi),                                                                                                 \
     .kind = FUNC_SCALAR,                                                                                              \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = FUNC_DETERMINISTIC | FUNC_FOLDABLE | (extra)}

/* CALL --list(service): the procedures the host registered (FUNC_HOSTED), by name; service keeps the one of that name.
 * The sink's state holds the registry id the next row is read from, zeroed before each input row. */
static cn_status proc_list(struct exec_ctx *ctx, const val_ref *args, uint32_t n, struct exec_proc_sink *sink)
{
    (void)n;
    uint32_t *next = (uint32_t *)(void *)sink->state;
    for (;; (*next)++) {
        const struct func_entry *entry = exec_func_get(ctx->funcs, *next);
        if (entry == nullptr) return CN_OK;
        if (entry->kind != FUNC_PROCEDURE_TABLE || (entry->flags & FUNC_HOSTED) == 0) continue;
        if (args[0].tag == FMT_TAG_STRING &&
            (args[0].u.s.len != entry->name_len || memcmp(args[0].u.s.ptr, entry->name, entry->name_len) != 0))
            continue;
        val_ref name = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)entry->name, entry->name_len}};
        CN_TRY(sink->row(sink, &name, 1)); // CN_PENDING: the row is not taken, and *next still names it
    }
}

static const struct func_column list_args[] = {{"service", 7, 1u << FMT_TAG_STRING | 1u << FMT_TAG_NULL}};
static const struct func_column list_outputs[] = {{"name", 4, 1u << FMT_TAG_STRING}};

static const struct func_entry builtins[] = {
    SCALAR("abs", fn_abs, 1, 1, NUMBERS | 1u | 1u << FMT_TAG_DURATION, NUMBERS | 1u | 1u << FMT_TAG_DURATION,
           FUNC_NULL_IN_NULL_OUT),
    SCALAR("coalesce", fn_coalesce, 1, UINT16_MAX, PLAN_TYPE_ANY_TAGS, PLAN_TYPE_ANY_TAGS, 0),
    /* CALL --list(service): the procedure names of the host, the Gremlin call() that names no service. */
    {.name = "--list",
     // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the procedure's pointer
     .impl = (const void *)(uintptr_t)proc_list,
     .name_len = sizeof "--list" - 1,
     .langs = CALL_LANGS,
     .arg_types = {1u << FMT_TAG_STRING | 1u << FMT_TAG_NULL},
     .argc_max = 1,
     .kind = FUNC_PROCEDURE_TABLE,
     .error_rule = FUNC_ERR_ANY,
     .side_effect = FUNC_FX_READS,
     .outputs = list_outputs,
     .n_outputs = 1,
     .args = list_args},
    /* CALL db.analyze(): no arguments, no output, writes KS_HIST in the calling transaction. */
    {.name = "db.analyze",
     .name_len = sizeof "db.analyze" - 1,
     .langs = CALL_LANGS,
     .op_kind = PLAN_OP_ANALYZE,
     .kind = FUNC_PROCEDURE_OPERATOR,
     .error_rule = FUNC_ERR_ANY,
     .side_effect = FUNC_FX_WRITES},
};
enum : uint32_t { N_BUILTINS = sizeof builtins / sizeof builtins[0] };

struct exec_funcs {
    mem_runtime *runtime;
    mem_slab slab;
    mem_account account;
    _Atomic uint32_t published; /* host entries readers may use */
    uint32_t pad;
    _Atomic(struct host_block *) more; /* the entries past this slab's, a chain of slabs */
    alignas(16) struct func_entry host[];
};
/* One more slab of host entries, linked before any of its entries is published and never unlinked. */
struct host_block {
    _Atomic(struct host_block *) next;
    mem_slab slab;
    alignas(16) struct func_entry rows[];
};
enum : uint32_t {
    HOST_FIRST = (MEM_SLAB_BYTES - sizeof(struct exec_funcs)) / sizeof(struct func_entry),
    HOST_BLOCK = (MEM_SLAB_BYTES - sizeof(struct host_block)) / sizeof(struct func_entry)
};

/* Host entry i, which the caller knows to be linked. */
static struct func_entry *host_at(const struct exec_funcs *funcs, uint32_t i)
{
    // NOLINTNEXTLINE(performance-no-int-to-ptr): drops const for the atomic loads and the entry a writer fills
    struct exec_funcs *own = (struct exec_funcs *)(uintptr_t)funcs;
    if (i < HOST_FIRST) return &own->host[i];
    struct host_block *block = atomic_load_explicit(&own->more, memory_order_acquire);
    for (i -= HOST_FIRST; i >= HOST_BLOCK; i -= HOST_BLOCK)
        block = atomic_load_explicit(&block->next, memory_order_acquire);
    return &block->rows[i];
}

cn_status exec_funcs_open(struct exec_funcs **out, mem_runtime *runtime, mem_account account)
{
    mem_slab slab;
    *out = nullptr;
    CN_TRY(mem_slab_get(runtime, account, &slab));
    struct exec_funcs *funcs = slab.ptr;
    *funcs = (struct exec_funcs){.runtime = runtime, .slab = slab, .account = account};
    *out = funcs;
    return CN_OK;
}

void exec_funcs_close(struct exec_funcs *funcs)
{
    if (funcs == nullptr) return;
    for (struct host_block *block = atomic_load_explicit(&funcs->more, memory_order_relaxed); block != nullptr;) {
        struct host_block *next = atomic_load_explicit(&block->next, memory_order_relaxed);
        mem_slab_put(funcs->runtime, funcs->account, block->slab);
        block = next;
    }
    mem_slab_put(funcs->runtime, funcs->account, funcs->slab);
}

/* The built-in tables in id order: this file's rows, then the builtin library's. */
static const struct func_entry *(*const tables[])(uint32_t *n) = {
    exec_fn_core_rows,  exec_fn_time_rows,    exec_fn_graphql_rows, exec_fn_sparql_rows,
    exec_agg_core_rows, exec_fn_gremlin_rows, exec_fn_element_rows, exec_effect_rows,
    exec_fn_gtype_rows, exec_fn_gby_rows, exec_agg_gremlin_rows};

const struct func_entry *exec_func_get(const struct exec_funcs *funcs, uint32_t id)
{
    if (id < N_BUILTINS) return &builtins[id];
    id -= N_BUILTINS;
    for (size_t tab = 0; tab < sizeof tables / sizeof tables[0]; tab++) {
        uint32_t n = 0;
        const struct func_entry *rows = tables[tab](&n);
        if (id < n) return &rows[id];
        id -= n;
    }
    if (funcs == nullptr) return nullptr;
    // NOLINTNEXTLINE(performance-no-int-to-ptr): drops const for the atomic load only
    uint32_t n = atomic_load_explicit(&((struct exec_funcs *)(uintptr_t)funcs)->published, memory_order_acquire);
    return id < n ? host_at(funcs, id) : nullptr;
}

uint32_t exec_func_id(const struct exec_funcs *funcs, const struct func_entry *entry)
{
    if (entry >= builtins && entry < builtins + N_BUILTINS) return (uint32_t)(entry - builtins);
    uint32_t base = N_BUILTINS;
    for (size_t tab = 0; tab < sizeof tables / sizeof tables[0]; tab++) {
        uint32_t n = 0;
        const struct func_entry *rows = tables[tab](&n);
        if (entry >= rows && entry < rows + n) return base + (uint32_t)(entry - rows);
        base += n;
    }
    if (entry >= funcs->host && entry < funcs->host + HOST_FIRST) return base + (uint32_t)(entry - funcs->host);
    base += HOST_FIRST;
    // NOLINTNEXTLINE(performance-no-int-to-ptr): drops const for the atomic loads only
    struct host_block *block =
        atomic_load_explicit(&((struct exec_funcs *)(uintptr_t)funcs)->more, memory_order_acquire);
    for (; block != nullptr; block = atomic_load_explicit(&block->next, memory_order_acquire), base += HOST_BLOCK)
        if (entry >= block->rows && entry < block->rows + HOST_BLOCK) return base + (uint32_t)(entry - block->rows);
    return UINT32_MAX;
}

static uint8_t fold(uint8_t chr)
{
    return chr >= 'A' && chr <= 'Z' ? (uint8_t)(chr + 32) : chr;
}

static bool name_is(const struct func_entry *known, cn_slice name)
{
    if (known->name_len != name.len) return false;
    for (uint32_t i = 0; i < known->name_len; i++)
        if (fold((uint8_t)known->name[i]) != fold(name.ptr[i])) return false;
    return true;
}

cn_status exec_func_find(const struct exec_funcs *funcs, uint32_t lang, cn_slice name, uint32_t argc,
                         const struct func_entry **out)
{
    *out = nullptr;
    uint32_t lang_bit = lang < 32 ? 1u << lang : 0;
    for (uint32_t id = 0;; id++) {
        const struct func_entry *entry = exec_func_get(funcs, id);
        if (entry == nullptr) return CN_ERR_NOT_FOUND;
        if ((entry->langs & lang_bit) != 0 && argc >= entry->argc_min && argc <= entry->argc_max &&
            name_is(entry, name)) {
            *out = entry;
            return CN_OK;
        }
    }
}

/* One registering thread at a time (api); readers see an entry only once it is whole. */
cn_status exec_func_register(struct exec_funcs *funcs, const struct func_entry *entry)
{
    if (entry->name == nullptr || entry->name_len == 0 || entry->argc_min > entry->argc_max) return CN_ERR_ARGUMENT;
    for (uint32_t id = 0;; id++) {
        const struct func_entry *known = exec_func_get(funcs, id);
        if (known == nullptr) break;
        if ((known->langs & entry->langs) != 0 &&
            name_is(known, (cn_slice){(const uint8_t *)entry->name, entry->name_len}))
            return CN_ERR_ARGUMENT;
    }
    uint32_t n = atomic_load_explicit(&funcs->published, memory_order_relaxed);
    if (n >= HOST_FIRST && (n - HOST_FIRST) % HOST_BLOCK == 0) {
        // The entry starts a slab: it is linked after the last one before the entry is counted.
        mem_slab slab;
        CN_TRY(mem_slab_get(funcs->runtime, funcs->account, &slab));
        struct host_block *block = slab.ptr;
        atomic_init(&block->next, nullptr);
        block->slab = slab;
        _Atomic(struct host_block *) *link = &funcs->more;
        for (struct host_block *at = nullptr; (at = atomic_load_explicit(link, memory_order_relaxed)) != nullptr;)
            link = &at->next;
        atomic_store_explicit(link, block, memory_order_release);
    }
    *host_at(funcs, n) = *entry;
    atomic_store_explicit(&funcs->published, n + 1, memory_order_release);
    return CN_OK;
}
