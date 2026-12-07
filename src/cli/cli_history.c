/* The history file of the interactive CLI (22-cli.md): a fixed ring of slots written in place. */
#include <string.h>

#include "base.h"
#include "cli.h"
#include "os.h"

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (uint32_t i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static cn_status read_slot(struct cli_history *history, uint32_t slot)
{
    uint32_t done = 0;
    CN_TRY(os_file_read_at(history->file, (uint64_t)slot * CLI_HISTORY_SLOT, history->slot, CLI_HISTORY_SLOT, &done));
    return done == CLI_HISTORY_SLOT ? CN_OK : CN_ERR_IO;
}

cn_status cli_history_open(struct cli_history *history, const char *dir)
{
    memset(history, 0, sizeof *history);
    os_dir *held = nullptr;
    CN_TRY(os_dir_open(dir, &held, nullptr));
    os_file *file = nullptr;
    const uint32_t flags = OS_READ | OS_WRITE | OS_NO_FOLLOW;
    cn_status status = os_dir_open_file(held, "history", flags, &file, nullptr);
    bool fresh = false;
    if (status != CN_OK) {
        status = os_dir_create_file(held, "history", flags, &file, nullptr);
        fresh = status == CN_OK;
    }
    os_dir_close(held);
    CN_TRY(status);
    history->file = file;
    uint64_t size = 0;
    status = os_file_size(file, &size);
    for (uint32_t slot = 0; status == CN_OK && fresh && slot < CLI_HISTORY_SLOTS; slot++)
        status = os_file_write_at(file, (uint64_t)slot * CLI_HISTORY_SLOT, history->slot, CLI_HISTORY_SLOT);
    if (status == CN_OK && !fresh && size != (uint64_t)CLI_HISTORY_SLOTS * CLI_HISTORY_SLOT)
        status = CN_ERR_CORRUPT_TRUNCATED;
    for (uint32_t slot = 0; status == CN_OK && !fresh && slot < CLI_HISTORY_SLOTS; slot++) {
        status = read_slot(history, slot);
        if (status != CN_OK) break;
        const uint32_t seq = get32(history->slot), len = get32(history->slot + 4);
        history->seq[slot] = len <= CLI_HISTORY_ENTRY_MAX ? seq : 0;
        if (history->seq[slot] > history->newest) history->newest = history->seq[slot];
    }
    if (status != CN_OK) cli_history_close(history);
    return status;
}

void cli_history_close(struct cli_history *history)
{
    if (history->file != nullptr) os_file_close(history->file);
    history->file = nullptr;
}

cn_status cli_history_add(struct cli_history *history, const uint8_t *text, uint32_t len)
{
    if (history->file == nullptr || len == 0 || len > CLI_HISTORY_ENTRY_MAX) return CN_OK;
    uint32_t oldest = 0;
    for (uint32_t slot = 1; slot < CLI_HISTORY_SLOTS; slot++)
        if (history->seq[slot] < history->seq[oldest]) oldest = slot;
    // A sequence number that would wrap renumbers nothing: the ring is that old only after 4 billion entries.
    if (history->newest == UINT32_MAX - 1) return CN_OK;
    memset(history->slot, 0, sizeof history->slot);
    put32(history->slot, history->newest + 1);
    put32(history->slot + 4, len);
    memcpy(history->slot + 8, text, len);
    CN_TRY(os_file_write_at(history->file, (uint64_t)oldest * CLI_HISTORY_SLOT, history->slot, CLI_HISTORY_SLOT));
    history->seq[oldest] = ++history->newest;
    return CN_OK;
}

uint32_t cli_history_older(const struct cli_history *history, uint32_t before)
{
    uint32_t best = 0;
    for (uint32_t slot = 0; slot < CLI_HISTORY_SLOTS; slot++)
        if (history->seq[slot] < before && history->seq[slot] > best) best = history->seq[slot];
    return best;
}

uint32_t cli_history_newer(const struct cli_history *history, uint32_t after)
{
    uint32_t best = 0;
    for (uint32_t slot = 0; slot < CLI_HISTORY_SLOTS; slot++)
        if (history->seq[slot] > after && (best == 0 || history->seq[slot] < best)) best = history->seq[slot];
    return best;
}

cn_status cli_history_read(struct cli_history *history, uint32_t seq, uint32_t *len)
{
    *len = 0;
    for (uint32_t slot = 0; slot < CLI_HISTORY_SLOTS; slot++) {
        if (seq == 0 || history->seq[slot] != seq) continue;
        CN_TRY(read_slot(history, slot));
        *len = get32(history->slot + 4);
        return *len <= CLI_HISTORY_ENTRY_MAX ? CN_OK : CN_ERR_CORRUPT_TRUNCATED;
    }
    return CN_ERR_NOT_FOUND;
}
