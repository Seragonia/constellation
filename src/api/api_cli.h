/* The CLI's memory, internal to api/ and used only by the CLI program (01-memory.md "the CLI", 22-cli.md): slabs of the
 * CLI's own account, small objects bump-allocated in them, and chains of slabs for values of any size. It is not in
 * constellation.h, because the CLI is the only caller. */
#ifndef CN_API_CLI_H
#define CN_API_CLI_H

#include <stdint.h>

#include "constellation.h"

enum : uint32_t {
    API_CLI_SLABS = 4,            /* the CLI's account: granted at runtime init */
    CLI_SLAB_BYTES = 65536,       /* one slab: MEM_SLAB_BYTES */
    CLI_SLAB_PAYLOAD = 65536 - 8, /* a slab's bytes after the link of a chain */
};

/* Called by the CLI before its first cn_open. Without it the runtime has no CLI account, and the cn_cli_* calls fail.
 */
void api_runtime_cli_enable(void);

/* One slab of CLI_SLAB_BYTES from the CLI's account. 4 are granted at runtime init, and more while mem_grant_grow
 * allows. CN_ERR_MEMORY_LIMIT when the account is at its grant and the grant cannot grow. */
cn_status cn_cli_slab_get(uint8_t **out);
/* Gives a slab back. The grant above the initial 4 shrinks back as far as it is unused. */
void cn_cli_slab_put(uint8_t *slab);
/* A small object, 8-byte aligned, bump-allocated in slabs of the CLI. bytes is at most CLI_SLAB_PAYLOAD. */
cn_status cn_cli_alloc(uint32_t bytes, void **out);
/* Frees every cn_cli_alloc object and its slabs. */
void cn_cli_reset(void);
/* cn_bind_text and cn_bind_value_begin for the parameter at index (in cn_stmt_param_name's order), so the CLI matches a
 * name of any length in pieces and never holds it whole. */
cn_status cn_cli_bind_text_at(cn_stmt, uint32_t index, uint32_t type, const char *text, uint64_t len, cn_error *err);
cn_status cn_cli_bind_value_begin_at(cn_stmt, uint32_t index, cn_value_writer *out);

/* A chain of slabs holding bytes. The first 8 bytes of each slab link to the next, and the payload follows. len counts
 * the bytes held. Every slab but the last is full. */
struct cli_chain {
    uint8_t *first, *last;
    uint64_t len;
};
cn_status cli_chain_append(struct cli_chain *c, const uint8_t *bytes, uint64_t n);
/* The bytes at offset, which is below len. Returns how many are contiguous from *ptr, at most the rest of the slab. */
uint32_t cli_chain_at(const struct cli_chain *c, uint64_t offset, const uint8_t **ptr);
/* Gives every slab in the chain back, and empties it. */
void cli_chain_free(struct cli_chain *c);
/* cn_bind_text's CN_TYPE_JSON for the parameter at the given index, from the len bytes of the chain at the offset, so
 * that a JSON value of any length is never held whole. */
cn_status cn_cli_bind_json_at(cn_stmt, uint32_t index, const struct cli_chain *chain, uint64_t offset, uint64_t len);

#endif
