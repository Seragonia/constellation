/* The CLI's memory: the slabs of its account, bump allocation in them, and chains of slabs. The account is the
 * runtime's (api_runtime.c opens it when the CLI enabled it), so every call here needs a live runtime. */
#include <string.h>

#include "api_cli.h"
#include "api_internal.h"

static_assert(CLI_SLAB_BYTES == MEM_SLAB_BYTES, "the CLI's slab is the engine's slab");

/* Bump allocation: each slab links to the previous one, and cur..cur+left is what is still free in the newest. */
struct cli_bump {
    uint8_t *head, *cur;
    uint32_t left;
};
static struct cli_bump g_bump;

static uint8_t *link_read(const uint8_t *slab)
{
    uint8_t *next = nullptr;
    memcpy(&next, slab, sizeof next);
    return next;
}

static void link_write(uint8_t *slab, uint8_t *next)
{
    memcpy(slab, &next, sizeof next);
}

cn_status cn_cli_slab_get(uint8_t **out)
{
    *out = nullptr;
    struct api_runtime *runtime = api_runtime_live();
    if (runtime == nullptr || runtime->cli_account == 0) return CN_ERR_HANDLE_CLOSED;
    mem_slab slab = {nullptr};
    cn_status status = mem_slab_get(runtime->mem, runtime->cli_account, &slab);
    if (status == CN_ERR_NO_GRANT && mem_grant_grow(runtime->mem, runtime->cli_account, 1)) {
        runtime->cli_extra++;
        status = mem_slab_get(runtime->mem, runtime->cli_account, &slab);
    }
    if (status == CN_OK) {
        *out = slab.ptr;
        return CN_OK;
    }
    return status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status;
}

void cn_cli_slab_put(uint8_t *slab)
{
    struct api_runtime *runtime = api_runtime_live();
    mem_slab_put(runtime->mem, runtime->cli_account, (mem_slab){.ptr = slab});
    if (runtime->cli_extra != 0 && mem_grant_shrink(runtime->mem, runtime->cli_account, 1) == 1) runtime->cli_extra--;
}

cn_status cn_cli_alloc(uint32_t bytes, void **out)
{
    *out = nullptr;
    if (bytes > CLI_SLAB_PAYLOAD) return CN_ERR_ARGUMENT;
    uint32_t need = (bytes + 7) & ~7u;
    if (g_bump.cur == nullptr || g_bump.left < need) {
        uint8_t *slab = nullptr;
        CN_TRY(cn_cli_slab_get(&slab));
        link_write(slab, g_bump.head);
        g_bump.head = slab;
        g_bump.cur = slab + 8;
        g_bump.left = CLI_SLAB_PAYLOAD;
    }
    *out = g_bump.cur;
    g_bump.cur += need;
    g_bump.left -= need;
    return CN_OK;
}

void cn_cli_reset(void)
{
    for (uint8_t *slab = g_bump.head; slab != nullptr;) {
        uint8_t *next = link_read(slab);
        cn_cli_slab_put(slab);
        slab = next;
    }
    g_bump = (struct cli_bump){0};
}

cn_status cli_chain_append(struct cli_chain *c, const uint8_t *bytes, uint64_t n)
{
    while (n > 0) {
        uint64_t in_last = c->len % CLI_SLAB_PAYLOAD;
        if (c->len == 0 || in_last == 0) {
            uint8_t *slab = nullptr;
            CN_TRY(cn_cli_slab_get(&slab));
            link_write(slab, nullptr);
            if (c->last == nullptr)
                c->first = slab;
            else
                link_write(c->last, slab);
            c->last = slab;
            in_last = 0;
        }
        uint64_t room = CLI_SLAB_PAYLOAD - in_last;
        uint64_t take = n < room ? n : room;
        memcpy(c->last + 8 + in_last, bytes, take);
        c->len += take;
        bytes += take;
        n -= take;
    }
    return CN_OK;
}

uint32_t cli_chain_at(const struct cli_chain *c, uint64_t offset, const uint8_t **ptr)
{
    const uint8_t *slab = c->first;
    for (uint64_t k = offset / CLI_SLAB_PAYLOAD; k > 0 && slab != nullptr; k--) slab = link_read(slab);
    uint64_t in = offset % CLI_SLAB_PAYLOAD;
    uint64_t left = c->len - offset;
    uint64_t room = CLI_SLAB_PAYLOAD - in;
    *ptr = slab + 8 + in;
    return (uint32_t)(left < room ? left : room);
}

void cli_chain_free(struct cli_chain *c)
{
    for (uint8_t *slab = c->first; slab != nullptr;) {
        uint8_t *next = link_read(slab);
        cn_cli_slab_put(slab);
        slab = next;
    }
    *c = (struct cli_chain){0};
}
