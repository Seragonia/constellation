/* Checkpoint and recovery: two root slots, the epoch log, crashes, unreadable sectors, halts and a full disk. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TXN_COUNT     3
#define LOG_CAPACITY  2
#define PAGE_COUNT    4
#define MAX_BEGINS    4
#define MAX_CRASHES   2
#define MAX_DISK_FULL 2
#define MAX_FAULTS    1
#define NOPAGE        255

#define MODEL_NAME       "checkpoint_recovery"
#define MODEL_MAX_ACTS   64
#define MODEL_MAX_STATES (1u << 24)

/* CN_MODEL_BROKEN=1 skips the second root write. CN_MODEL_BROKEN=rule breaks only that rule. */
enum broken_rule {
    RULE_UNREADABLE_SLOT_REFUSED = 2, /* an unreadable slot fails the open although the other is valid */
    RULE_NO_SLOT_OVERWRITE,           /* replay runs before the unreadable slot is overwritten with r */
    RULE_CANDIDATE_AS_INVALID,        /* an unreadable block of the candidate batch counts as invalid */
    RULE_OUTSIDE_REFUSED,             /* an unreadable block outside the candidate batch fails the open */
    RULE_CLEANER_HALTS_BUF_ONLY,      /* a failed cleaner write halts the file but not the log */
    RULE_LOG_HALTS_LOG_ONLY,          /* a failed log sync halts the log but not the checkpoint */
    RULE_ZERO_BEFORE_ROOTS,           /* unreadable blocks are zeroed before both slots hold r' */
};
#define RULE_BROKEN(rule) (CN_MODEL_BROKEN == (rule))

enum { ST_IDLE, ST_BEGUN, ST_WRITTEN, ST_SYNCED, ST_ACKED, ST_UNKNOWN };
enum { W_NONE, W_BATCH, W_ROOT };
enum { PATH_LOG, PATH_CKPT };
enum { BAD_OVW = 1, BAD_PGW = 2, BAD_CSN = 4, BAD_ACK = 8 };
enum { H_LOG = 1, H_BUF = 2 };
/* Crash fates of a root write and of a batch write. */
enum { ROOT_KEPT, ROOT_LANDED, ROOT_TORN, ROOT_UNREADABLE, ROOT_FATES };
enum { BATCH_LOST, BATCH_LANDED, BATCH_UNREADABLE, BATCH_TORN_NEXT_UNREADABLE, BATCH_FATES };
/* Recovery arguments: one read that fails twice on a healthy sector, and the accept-loss open flag. */
enum { FAULT_NONE, FAULT_SLOT0, FAULT_SLOT1, FAULT_BLOCK0, FAULT_COUNT = FAULT_BLOCK0 + LOG_CAPACITY };
#define ARG_ACCEPT_LOSS 8u

enum {
    K_BEGIN,
    K_ABORT,
    K_LOG_WRITE,
    K_LOG_SYNC,
    K_LOG_SYNC_FAIL,
    K_CLEAN_FAIL,
    K_ACK,
    K_CKPT_START,
    K_CKPT_HOLD_QUEUE,
    K_CKPT_FREEZE,
    K_CKPT_FLUSH,
    K_CKPT_SYNC,
    K_CKPT_WRITE_ROOT,
    K_CKPT_SYNC_ROOT,
    K_CKPT_WRITE_OTHER_ROOT,
    K_CKPT_SYNC_OTHER_ROOT,
    K_CKPT_RELEASE,
    K_CRASH,
    K_RECOVER_BEGIN,
    K_RECOVER_FIX_SLOT,
    K_RECOVER_FIX_SYNC,
    K_RECOVER_REPLAY,
    K_RECOVER_WRITE_OTHER,
    K_RECOVER_SYNC_OTHER,
    K_RECOVER_SKIP_OTHER,
    K_RECOVER_WRITE_ROOT,
    K_RECOVER_SYNC_ROOT,
    K_RECOVER_SKIP_ROOT,
    K_RECOVER_DONE,
    K_DISK_FULL,
    K_SPACE_FREED,
    K_KIND_COUNT
};

/* status_top: the largest csn whose status entry the image holds. freed_page: the page the previous root
   reached, still listed as freed (KS_FREED) in this one, so not free in its space map. */
struct root {
    uint8_t generation, checkpoint_csn, log_epoch, image_page, freed_page, status_top;
};
struct root_slot {
    uint8_t valid, unreadable;
    struct root root;
};
struct log_record {
    uint8_t epoch, csn, durable, unreadable;
};
struct txn {
    uint8_t state, path, csn;
};

typedef struct {
    uint8_t alive, epoch, next_csn, published_csn, begins, disk_full, full_events, crash_count, violations, faults;
    struct root_slot root_slots[2];
    struct log_record log_blocks[LOG_CAPACITY];
    struct txn txns[TXN_COUNT];
    /* lost in a crash: everything from write_state to the end */
    uint8_t write_state, write_slot, write_txn, log_pos, reserved_page, halted;
    uint8_t ckpt_phase, ckpt_txn, ckpt_page, ckpt_csn,
        checkpoint_log_epoch; /* ckpt_txn is the transaction + 1, 0 for none */
    uint8_t recover_phase, recover_slot, recover_top_csn, recover_fix_slot, recover_replays, recover_zero;
    struct root write_root, recover_root;
} model_state;

static void forget_volatile(model_state *state)
{
    memset(&state->write_state, 0, sizeof *state - offsetof(model_state, write_state));
}

#include "state_search.h"

static uint8_t to_u8(int value)
{
    return (uint8_t)value;
}

static uint8_t bit(int index)
{
    return (uint8_t)(1u << index);
}

static bool root_eq(const struct root *left, const struct root *right)
{
    return memcmp(left, right, sizeof *left) == 0;
}

/* Index of the valid slot with the higher generation among those readable, slot 0 on a tie, or -1 if there is none. */
static int newest_readable(const model_state *state, uint8_t unread_mask)
{
    bool ok0 = state->root_slots[0].valid && !(unread_mask & 1u);
    bool ok1 = state->root_slots[1].valid && !(unread_mask & 2u);
    if (ok0 && ok1) return state->root_slots[1].root.generation > state->root_slots[0].root.generation ? 1 : 0;
    if (ok0) return 0;
    if (ok1) return 1;
    return -1;
}

static int newest_slot(const model_state *state)
{
    return newest_readable(state, 0);
}

static bool epoch_named(const model_state *state, uint8_t epoch)
{
    for (int i = 0; i < 2; i++)
        if (state->root_slots[i].valid && state->root_slots[i].root.log_epoch == epoch) return true;
    return false;
}

static uint8_t reachable_pages(const model_state *state)
{
    uint8_t mask = 0;
    for (int i = 0; i < 2; i++)
        if (state->root_slots[i].valid) mask = (uint8_t)(mask | (1u << state->root_slots[i].root.image_page));
    return mask;
}

/* The live engine knows both slots: a page that no valid slot reaches is free once C8 released it. */
static uint8_t first_free_page(const model_state *state)
{
    unsigned taken = (unsigned)(reachable_pages(state) | state->reserved_page);
    for (uint8_t page = 0; page < PAGE_COUNT; page++)
        if (!(taken & (1u << page))) return page;
    return NOPAGE;
}

/* Recovery knows only r: a page is free if the space map of r has it free (sm_alloc). */
static uint8_t first_free_in_root(const struct root *root)
{
    for (uint8_t page = 0; page < PAGE_COUNT; page++)
        if (page != root->image_page && page != root->freed_page) return page;
    return NOPAGE;
}

static uint8_t durable_max_csn(const model_state *state)
{
    uint8_t highest = 0;
    for (int i = 0; i < 2; i++)
        if (state->root_slots[i].valid && state->root_slots[i].root.status_top > highest)
            highest = state->root_slots[i].root.status_top;
    for (int j = 0; j < LOG_CAPACITY; j++)
        if (state->log_blocks[j].epoch != 0 && state->log_blocks[j].durable && state->log_blocks[j].csn > highest)
            highest = state->log_blocks[j].csn;
    return highest;
}

/* The commits a root reaches: its image (csn 1 to checkpoint_csn) plus the durable batches of its epoch that
   follow in order, ending at the first block that is invalid or unreadable (bit j of unread_mask: block j). */
static uint32_t root_chain(const model_state *state, const struct root *root, uint8_t unread_mask, uint8_t *chain_len,
                           uint8_t *top_csn)
{
    uint32_t mask = (1u << (root->checkpoint_csn + 1)) - 2u;
    uint8_t expect_csn = to_u8(root->checkpoint_csn + 1);
    *chain_len = 0;
    for (int j = 0; j < LOG_CAPACITY; j++) {
        const struct log_record *record = &state->log_blocks[j];
        if (record->unreadable || (unread_mask & (1u << j)) || record->epoch != root->log_epoch || !record->durable ||
            record->csn != expect_csn)
            break;
        mask |= 1u << expect_csn;
        expect_csn++;
        (*chain_len)++;
    }
    *top_csn = to_u8(expect_csn - 1);
    return mask;
}

static uint32_t recoverable_csns(const model_state *state)
{
    int newest = newest_slot(state);
    uint8_t chain_len, top_csn;
    if (newest < 0) return 0;
    return root_chain(state, &state->root_slots[newest].root, 0, &chain_len, &top_csn);
}

static bool slot_needs_write(const model_state *state, uint8_t slot)
{
    return !(state->root_slots[slot].valid && root_eq(&state->root_slots[slot].root, &state->recover_root));
}

static void ack_ckpt_txn(model_state *next)
{
    if (next->ckpt_txn) {
        next->txns[next->ckpt_txn - 1].state = ST_ACKED;
        next->published_csn = next->txns[next->ckpt_txn - 1].csn;
    }
}

static void halt(model_state *next, uint8_t flags)
{
    next->halted = to_u8(next->halted | flags);
}

/* R6 and R5a: the candidate batch is block p alone here (one block per batch). Returns false when the open
   fails with CN_ERR_IO; sets the blocks R10 zeroes. */
static bool judge_unreadable(const model_state *state, uint8_t candidate, uint8_t unread_mask, bool accept_loss,
                             uint8_t *zero)
{
    *zero = 0;
    for (uint8_t j = candidate; j < LOG_CAPACITY; j++) {
        if (!state->log_blocks[j].unreadable && !(unread_mask & (1u << j))) continue;
        if (j == candidate && !accept_loss && !RULE_BROKEN(RULE_CANDIDATE_AS_INVALID)) return false;
        if (j != candidate && RULE_BROKEN(RULE_OUTSIDE_REFUSED)) return false;
        *zero = (uint8_t)(*zero | (1u << j));
    }
    return true;
}

static bool recover_begin(const model_state *state, uint8_t arg, model_state *next)
{
    uint8_t fault = (uint8_t)(arg % ARG_ACCEPT_LOSS), slot_unread = 0, block_unread = 0, zero, chain_len, top_csn;
    bool accept_loss = arg & ARG_ACCEPT_LOSS, seen = false;
    if (state->alive || state->recover_phase != 0 || fault >= FAULT_COUNT) return false;
    /* A transient read failure hits a healthy sector. The flag is a user's choice after a refused open. */
    if (fault == FAULT_SLOT0 || fault == FAULT_SLOT1) {
        if (!state->root_slots[fault - FAULT_SLOT0].valid || accept_loss) return false;
        slot_unread = bit(fault - FAULT_SLOT0);
    }
    if (fault >= FAULT_BLOCK0) {
        const struct log_record *record = &state->log_blocks[fault - FAULT_BLOCK0];
        if (record->epoch == 0 || record->unreadable || accept_loss) return false;
        block_unread = bit(fault - FAULT_BLOCK0);
    }
    for (int i = 0; i < 2; i++)
        if (state->root_slots[i].unreadable) slot_unread |= bit(i);
    int newest = newest_readable(state, slot_unread);
    if (newest < 0) return false; /* CN_ERR_IO or CN_ERR_CORRUPT_ROOT, nothing written */
    if (slot_unread && RULE_BROKEN(RULE_UNREADABLE_SLOT_REFUSED)) return false;
    const struct root *root_ref = &state->root_slots[newest].root;
    (void)root_chain(state, root_ref, block_unread, &chain_len, &top_csn);
    if (!judge_unreadable(state, chain_len, block_unread, accept_loss, &zero)) return false;
    if (accept_loss && !(zero & (1u << chain_len))) return false; /* the flag only follows a refused open */
    for (int j = 0; j < LOG_CAPACITY; j++)
        if (state->log_blocks[j].epoch == root_ref->log_epoch && !state->log_blocks[j].unreadable &&
            !(block_unread & (1u << j)))
            seen = true;
    if (chain_len > 0 && state->disk_full) return false; /* CN_ERR_DISK_FULL, nothing written */
    next->recover_slot = to_u8(newest);
    next->recover_top_csn = top_csn;
    next->recover_root = *root_ref;
    next->recover_replays = chain_len;
    next->recover_zero = zero;
    if (seen || zero)
        next->recover_root = (struct root){
            .generation = to_u8(root_ref->generation + (seen ? 1 : 0)),
            .checkpoint_csn = top_csn,
            .log_epoch = to_u8(root_ref->log_epoch + (seen ? 1 : 0)),
            .image_page = root_ref->image_page,
            .freed_page = root_ref->freed_page,
            .status_top = top_csn,
        };
    if (slot_unread & (1u << (1 - newest)) && !RULE_BROKEN(RULE_NO_SLOT_OVERWRITE)) {
        /* The slot that could not be read may hold a newer root whose pages are free in r: overwrite it with
           r before replay writes any page. */
        next->recover_fix_slot = to_u8(2 - newest);
        next->recover_phase = 10;
        return true;
    }
    next->recover_phase = 9;
    return true;
}

/* R10's zero blocks; a block that could not be read may belong to the epoch the other slot names until both
   slots hold r'. */
static void zero_unreadable(const model_state *state, model_state *next)
{
    for (int j = 0; j < LOG_CAPACITY; j++)
        if (state->recover_zero & (1u << j)) next->log_blocks[j] = (struct log_record){0};
}

/* R9: replay into a page that is free in r. */
static bool recover_replay(const model_state *state, model_state *next)
{
    if (state->recover_replays > 0) {
        uint8_t page = first_free_in_root(&state->root_slots[state->recover_slot].root);
        if (page == NOPAGE) return false;
        if (reachable_pages(state) & (1u << page)) next->violations = to_u8(next->violations | BAD_PGW);
        next->reserved_page = (uint8_t)(1u << page);
        next->recover_root.freed_page = next->recover_root.image_page;
        next->recover_root.image_page = page;
    }
    if (RULE_BROKEN(RULE_ZERO_BEFORE_ROOTS)) zero_unreadable(state, next);
    next->recover_phase = 1;
    return true;
}

/* Applies an action if it is enabled in state. Otherwise returns false and leaves next unspecified. */
static bool step(const model_state *state, uint32_t code, model_state *next)
{
    uint8_t kind = to_u8((int)(code / 16)), arg = to_u8((int)(code % 16));
    *next = *state;
    switch (kind) {
    case K_BEGIN: {
        uint8_t txn = to_u8(arg / 2);
        if (!state->alive || state->txns[txn].state != ST_IDLE || state->begins >= MAX_BEGINS) return false;
        next->txns[txn].state = ST_BEGUN;
        next->txns[txn].path = to_u8(arg % 2);
        next->begins++;
        return true;
    }
    case K_ABORT:
        if (!state->alive || arg >= TXN_COUNT || state->txns[arg].state != ST_BEGUN || !state->disk_full ||
            state->ckpt_txn == arg + 1)
            return false;
        next->txns[arg].state = ST_IDLE;
        return true;
    case K_LOG_WRITE: {
        uint8_t log_index = state->log_pos, csn = state->next_csn;
        if (!state->alive || arg >= TXN_COUNT || state->txns[arg].state != ST_BEGUN ||
            state->txns[arg].path != PATH_LOG || (state->halted & H_LOG))
            return false;
        if ((state->ckpt_phase != 0 && state->ckpt_phase != 1) || state->write_state != W_NONE ||
            log_index >= LOG_CAPACITY)
            return false;
        if (csn <= durable_max_csn(state)) next->violations = to_u8(next->violations | BAD_CSN);
        if (state->log_blocks[log_index].epoch != 0 && epoch_named(state, state->log_blocks[log_index].epoch))
            next->violations = to_u8(next->violations | BAD_OVW);
        next->log_blocks[log_index] = (struct log_record){.epoch = state->epoch, .csn = csn};
        next->log_pos = to_u8(log_index + 1);
        next->next_csn = to_u8(csn + 1);
        next->write_state = W_BATCH;
        next->write_txn = arg;
        next->txns[arg].state = ST_WRITTEN;
        next->txns[arg].csn = csn;
        return true;
    }
    case K_LOG_SYNC:
        if (!state->alive || state->write_state != W_BATCH || (state->halted & H_LOG)) return false;
        next->log_blocks[state->log_pos - 1].durable = 1;
        next->write_state = W_NONE;
        next->txns[state->write_txn].state = ST_SYNCED;
        next->published_csn = state->txns[state->write_txn].csn;
        return true;
    case K_LOG_SYNC_FAIL:
        /* The batch's csn and status entry exist in memory, but the batch is never published. */
        if (!state->alive || state->write_state != W_BATCH || state->faults >= MAX_FAULTS) return false;
        next->faults++;
        next->write_state = W_NONE;
        next->txns[state->write_txn].state = ST_UNKNOWN;
        halt(next, RULE_BROKEN(RULE_LOG_HALTS_LOG_ONLY) ? H_LOG : H_LOG | H_BUF);
        return true;
    case K_CLEAN_FAIL:
        if (!state->alive || state->faults >= MAX_FAULTS || state->halted) return false;
        next->faults++;
        halt(next, RULE_BROKEN(RULE_CLEANER_HALTS_BUF_ONLY) ? H_BUF : H_LOG | H_BUF);
        return true;
    case K_ACK:
        if (!state->alive || arg >= TXN_COUNT || state->txns[arg].state != ST_SYNCED || (state->halted & H_LOG))
            return false;
        if (state->halted) next->violations = to_u8(next->violations | BAD_ACK);
        next->txns[arg].state = ST_ACKED;
        return true;
    case K_CKPT_START: {
        int pending_ckpt = -1;
        if (!state->alive || state->ckpt_phase != 0 || state->write_state != W_NONE || state->disk_full ||
            (state->halted & H_BUF))
            return false;
        for (int txn = 0; txn < TXN_COUNT; txn++)
            if (state->txns[txn].state == ST_BEGUN && state->txns[txn].path == PATH_CKPT) {
                pending_ckpt = txn;
                break;
            }
        if (state->log_pos == 0 && pending_ckpt < 0 && !state->halted) return false;
        uint8_t page = first_free_page(state);
        if (page == NOPAGE) return false;
        next->ckpt_phase = 1;
        next->ckpt_page = page;
        next->ckpt_txn = to_u8(pending_ckpt + 1);
        next->reserved_page = (uint8_t)(1u << page);
        return true;
    }
    case K_CKPT_HOLD_QUEUE:
        if (!state->alive || state->ckpt_phase != 1 || state->write_state != W_NONE) return false;
        next->ckpt_phase = 2;
        if (state->ckpt_txn) {
            uint8_t csn = state->next_csn;
            if (csn <= durable_max_csn(state)) next->violations = to_u8(next->violations | BAD_CSN);
            next->next_csn = to_u8(csn + 1);
            next->txns[state->ckpt_txn - 1].state = ST_WRITTEN;
            next->txns[state->ckpt_txn - 1].csn = csn;
        }
        return true;
    case K_CKPT_FREEZE:
        if (!state->alive || state->ckpt_phase != 2) return false;
        next->ckpt_csn = to_u8(state->ckpt_txn ? state->next_csn - 1 : state->published_csn);
        next->checkpoint_log_epoch = to_u8(state->epoch + 1);
        next->ckpt_phase = 3;
        return true;
    case K_CKPT_FLUSH:
        if (!state->alive || state->ckpt_phase != 3 || (state->halted & H_BUF)) return false;
        if (reachable_pages(state) & (1u << state->ckpt_page)) next->violations = to_u8(next->violations | BAD_PGW);
        next->ckpt_phase = 4;
        return true;
    case K_CKPT_SYNC:
        /* The log run is in the database file, so this sync also makes every written block durable. */
        if (!state->alive || state->ckpt_phase != 4) return false;
        for (int j = 0; j < LOG_CAPACITY; j++)
            if (state->log_blocks[j].epoch == state->epoch) next->log_blocks[j].durable = 1;
        next->ckpt_phase = 5;
        return true;
    case K_CKPT_WRITE_ROOT: {
        int newest = newest_slot(state);
        bool both_valid = state->root_slots[0].valid && state->root_slots[1].valid;
        if (!state->alive || state->ckpt_phase != 5 || state->write_state != W_NONE || newest < 0) return false;
        next->write_slot =
            to_u8((both_valid && state->root_slots[0].root.generation == state->root_slots[1].root.generation)
                      ? 0
                      : (newest == 0 ? 1 : 0));
        next->write_root = (struct root){
            .generation = to_u8(state->root_slots[newest].root.generation + 1),
            .checkpoint_csn = state->ckpt_csn,
            .log_epoch = state->checkpoint_log_epoch,
            .image_page = state->ckpt_page,
            .freed_page = state->root_slots[newest].root.image_page,
            .status_top = to_u8(state->next_csn - 1), /* every csn taken so far has its status entry */
        };
        next->write_state = W_ROOT;
        next->ckpt_phase = 6;
        return true;
    }
    case K_CKPT_SYNC_ROOT:
        if (!state->alive || state->ckpt_phase != 6 || state->write_state != W_ROOT) return false;
        next->root_slots[state->write_slot] = (struct root_slot){.valid = 1, .root = state->write_root};
        next->write_state = W_NONE;
#if CN_MODEL_BROKEN == 1
        /* Broken: the other slot is never written, so release runs while it still holds the old root. */
        next->ckpt_phase = 9;
        ack_ckpt_txn(next);
#else
        next->ckpt_phase = 7;
#endif
        return true;
    case K_CKPT_WRITE_OTHER_ROOT:
        if (!state->alive || state->ckpt_phase != 7 || state->write_state != W_NONE) return false;
        next->write_slot = to_u8(1 - state->write_slot);
        next->write_state = W_ROOT;
        next->ckpt_phase = 8;
        return true;
    case K_CKPT_SYNC_OTHER_ROOT:
        if (!state->alive || state->ckpt_phase != 8 || state->write_state != W_ROOT) return false;
        next->root_slots[state->write_slot] = (struct root_slot){.valid = 1, .root = state->write_root};
        next->write_state = W_NONE;
        next->ckpt_phase = 9;
        ack_ckpt_txn(next);
        return true;
    case K_CKPT_RELEASE:
        if (!state->alive || state->ckpt_phase != 9) return false;
        forget_volatile(next); /* nothing else is in flight here */
        next->halted = state->halted;
        next->epoch = state->checkpoint_log_epoch;
        return true;
    case K_CRASH: {
        uint8_t root_fate = to_u8(arg / BATCH_FATES), batch_fate = to_u8(arg % BATCH_FATES);
        if (!(state->alive || state->recover_phase > 0) || state->crash_count >= MAX_CRASHES) return false;
        if (state->write_state != W_ROOT && root_fate != ROOT_KEPT) return false;
        if (state->write_state != W_BATCH && batch_fate != BATCH_LOST) return false;
        if (state->write_state == W_ROOT) {
            struct root_slot *slot = &next->root_slots[state->write_slot];
            if (root_fate == ROOT_LANDED)
                *slot = (struct root_slot){.valid = 1, .root = state->write_root};
            else if (root_fate == ROOT_TORN)
                *slot = (struct root_slot){0};
            else if (root_fate == ROOT_UNREADABLE)
                *slot = (struct root_slot){.unreadable = 1};
        } else if (state->write_state == W_BATCH) {
            uint8_t last = to_u8(state->log_pos - 1);
            if (batch_fate == BATCH_LANDED) {
                next->log_blocks[last].durable = 1;
            } else if (batch_fate == BATCH_UNREADABLE) {
                next->log_blocks[last] = (struct log_record){.unreadable = 1};
            } else if (batch_fate == BATCH_TORN_NEXT_UNREADABLE) {
                /* A two-block batch: its first block is torn and the sector of its second is unreadable. */
                if (last + 1 >= LOG_CAPACITY) return false;
                next->log_blocks[last] = (struct log_record){0};
                next->log_blocks[last + 1] = (struct log_record){.unreadable = 1};
            } else {
                next->log_blocks[last] = (struct log_record){0};
            }
        }
        forget_volatile(next);
        next->alive = 0;
        next->crash_count++;
        for (int txn = 0; txn < TXN_COUNT; txn++)
            if (next->txns[txn].state != ST_ACKED) next->txns[txn] = (struct txn){0};
        return true;
    }
    case K_RECOVER_BEGIN: return recover_begin(state, arg, next);
    case K_RECOVER_FIX_SLOT:
        if (state->alive || state->recover_phase != 10) return false;
        next->write_state = W_ROOT;
        next->write_slot = to_u8(state->recover_fix_slot - 1);
        next->write_root = state->root_slots[state->recover_slot].root;
        next->recover_phase = 11;
        return true;
    case K_RECOVER_FIX_SYNC:
        if (state->alive || state->recover_phase != 11 || state->write_state != W_ROOT) return false;
        next->root_slots[state->write_slot] = (struct root_slot){.valid = 1, .root = state->write_root};
        next->write_state = W_NONE;
        next->recover_phase = 9;
        return true;
    case K_RECOVER_WRITE_OTHER: {
        uint8_t other_slot = to_u8(1 - state->recover_slot);
        if (state->alive || state->recover_phase != 1 || !slot_needs_write(state, other_slot)) return false;
        next->write_state = W_ROOT;
        next->write_slot = other_slot;
        next->write_root = state->recover_root;
        next->recover_phase = 2;
        return true;
    }
    case K_RECOVER_REPLAY:
        if (state->alive || state->recover_phase != 9) return false;
        return recover_replay(state, next);
    case K_RECOVER_SKIP_OTHER:
        if (state->alive || state->recover_phase != 1 || slot_needs_write(state, to_u8(1 - state->recover_slot)))
            return false;
        next->recover_phase = 3;
        return true;
    case K_RECOVER_SYNC_OTHER:
        if (state->alive || state->recover_phase != 2 || state->write_state != W_ROOT) return false;
        next->root_slots[state->write_slot] = (struct root_slot){.valid = 1, .root = state->write_root};
        next->write_state = W_NONE;
        next->recover_phase = 3;
        return true;
    case K_RECOVER_WRITE_ROOT:
        if (state->alive || state->recover_phase != 3 || !slot_needs_write(state, state->recover_slot)) return false;
        next->write_state = W_ROOT;
        next->write_slot = state->recover_slot;
        next->write_root = state->recover_root;
        next->recover_phase = 4;
        return true;
    case K_RECOVER_SKIP_ROOT:
        if (state->alive || state->recover_phase != 3 || slot_needs_write(state, state->recover_slot)) return false;
        next->recover_phase = 5;
        return true;
    case K_RECOVER_SYNC_ROOT:
        if (state->alive || state->recover_phase != 4 || state->write_state != W_ROOT) return false;
        next->root_slots[state->write_slot] = (struct root_slot){.valid = 1, .root = state->write_root};
        next->write_state = W_NONE;
        next->recover_phase = 5;
        return true;
    case K_RECOVER_DONE:
        if (state->alive || state->recover_phase != 5) return false;
        zero_unreadable(state, next);
        forget_volatile(next);
        next->alive = 1;
        next->epoch = state->recover_root.log_epoch;
        next->next_csn = to_u8(state->recover_top_csn + 1);
        next->published_csn = state->recover_top_csn;
        return true;
    case K_DISK_FULL:
        if (state->disk_full || state->full_events >= MAX_DISK_FULL) return false;
        next->disk_full = 1;
        next->full_events++;
        return true;
    case K_SPACE_FREED:
        if (!state->disk_full) return false;
        next->disk_full = 0;
        return true;
    default: return false;
    }
}

static uint32_t arg_count(int kind)
{
    if (kind == K_BEGIN) return 2 * TXN_COUNT;
    if (kind == K_ABORT || kind == K_LOG_WRITE || kind == K_ACK) return TXN_COUNT;
    if (kind == K_CRASH) return ROOT_FATES * BATCH_FATES;
    if (kind == K_RECOVER_BEGIN) return ARG_ACCEPT_LOSS + FAULT_COUNT;
    return 1;
}

static int model_acts(const model_state *state, uint32_t *acts)
{
    model_state scratch;
    int count = 0;
    for (int kind = 0; kind < K_KIND_COUNT; kind++)
        for (uint32_t arg = 0; arg < arg_count(kind); arg++) {
            uint32_t code = (uint32_t)kind * 16u + arg;
            if (step(state, code, &scratch)) acts[count++] = code;
        }
    return count;
}

static const char *model_apply(const model_state *state, uint32_t act, model_state *out)
{
    step(state, act, out);
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *acts, int n)
{
    if (state->violations & BAD_OVW) return "a log block of an epoch named by a durable root was overwritten";
    if (state->violations & BAD_PGW) return "a page reachable from a durable root was written";
    if (state->violations & BAD_CSN) return "a csn of a durable commit was issued again";
    if (state->violations & BAD_ACK) return "a commit was acknowledged after a failed write of the file";

    uint32_t acked = 0;
    for (int txn = 0; txn < TXN_COUNT; txn++)
        if (state->txns[txn].state == ST_ACKED) acked |= 1u << state->txns[txn].csn;
    if (acked & ~recoverable_csns(state)) return "an acknowledged commit is missing from the durable state";

    /* After a crash, an open with no failing read (with the accept-loss flag if it must) always succeeds once
       space is free. */
    if (!state->alive && state->recover_phase == 0 && !state->disk_full) {
        bool can_open = false;
        for (int i = 0; i < n; i++)
            if (acts[i] / 16 == K_RECOVER_BEGIN && acts[i] % ARG_ACCEPT_LOSS == FAULT_NONE) can_open = true;
        if (!can_open) return "a crash left a database that no open can recover";
    }
    return NULL;
}

static void model_print(const model_state *before, uint32_t act)
{
    static const char *const names[K_KIND_COUNT] = {
        "begin",
        "abort",
        "write the log batch",
        "sync the log batch",
        "the log sync fails",
        "a cleaner write fails",
        "acknowledge",
        "checkpoint starts",
        "checkpoint holds the commit queue",
        "checkpoint freezes the view",
        "checkpoint flushes pages",
        "checkpoint syncs pages",
        "checkpoint writes the first root",
        "checkpoint syncs the first root",
        "checkpoint writes the second root",
        "checkpoint syncs the second root",
        "checkpoint releases the queue",
        "crash",
        "recovery starts",
        "recovery overwrites the unreadable slot",
        "recovery syncs the overwritten slot",
        "recovery replays",
        "recovery writes the other root",
        "recovery syncs the other root",
        "recovery skips the other root",
        "recovery writes the recovered root",
        "recovery syncs the recovered root",
        "recovery skips the recovered root",
        "recovery done",
        "disk full",
        "space freed",
    };
    uint32_t kind = act / 16, arg = act % 16;
    (void)before;
    if (kind == K_BEGIN)
        printf("begin txn %u on the %s path", arg / 2, arg % 2 ? "checkpoint" : "log");
    else if (kind == K_CRASH)
        printf("crash (root write fate %u, batch fate %u)", arg / BATCH_FATES, arg % BATCH_FATES);
    else if (kind == K_RECOVER_BEGIN)
        printf("recovery starts (read fault %u%s)", arg % ARG_ACCEPT_LOSS,
               arg & ARG_ACCEPT_LOSS ? ", accept log loss" : "");
    else if (kind == K_ABORT || kind == K_LOG_WRITE || kind == K_ACK)
        printf("%s, txn %u", names[kind], arg);
    else
        printf("%s", names[kind]);
}

static model_state initial(void)
{
    model_state state = {0};
    state.alive = 1;
    for (int i = 0; i < 2; i++)
        state.root_slots[i] = (struct root_slot){
            .valid = 1,
            .root = {.generation = 1, .log_epoch = 1, .image_page = 0, .freed_page = NOPAGE},
        };
    state.epoch = 1;
    state.next_csn = 1;
    return state;
}

int main(void)
{
    model_state start = initial();
    uint32_t explored = 0;
    int result = search_run(&start, &explored);
    if (result == 0) printf("%s: %u states explored, no violation\n", MODEL_NAME, explored);
    return result;
}
