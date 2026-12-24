/* Commit queue, batches, serializable validation, publication and checkpoint commits. */
#include <stdint.h>

enum {
    TXN_COUNT = 3,
    KEY_COUNT = 4,
    QUEUE_MAX = TXN_COUNT,
    BATCH_MAX_BLOCKS = 2,
    CONFIG_COUNT = 4,
};

enum { KEY_X, KEY_Y, KEY_Z, KEY_CATALOG };
#define KEY_BIT(key) ((uint8_t)(1u << (key)))

enum { ISO_SNAPSHOT, ISO_SERIALIZABLE };
enum { PHASE_NONE, PHASE_ACTIVE, PHASE_QUEUED, PHASE_BATCH, PHASE_COMMITTING, PHASE_COMMITTED, PHASE_ABORTED };
enum { LEADER_IDLE, LEADER_ACCEPT, LEADER_WRITE_LOG, LEADER_SYNC_LOG, LEADER_CKPT, LEADER_PUBLISH };
enum {
    ACT_BEGIN,
    ACT_COMMIT,
    ACT_TAKE,
    ACT_ACCEPT,
    ACT_ACCEPT_FAIL,
    ACT_END_ACCEPT,
    ACT_WRITE_LOG_OK,
    ACT_WRITE_LOG_FAIL,
    ACT_SYNC_LOG_OK,
    ACT_SYNC_LOG_FAIL,
    ACT_PUBLISH,
    ACT_CKPT_OK,
    ACT_CKPT_FAIL_OLD,
    ACT_CKPT_FAIL_NEW,
    ACT_CHECKPOINT,
    ACT_COUNT
};

typedef struct {
    uint8_t isolation[TXN_COUNT];
    uint8_t read_keys[TXN_COUNT];
    uint8_t write_keys[TXN_COUNT];
    uint8_t checkpoint[TXN_COUNT];
} model_config;

static const model_config configs[CONFIG_COUNT] = {
    /* serializable, write skew in one batch */
    {{ISO_SERIALIZABLE, ISO_SERIALIZABLE, ISO_SERIALIZABLE},
     {KEY_BIT(KEY_Y), KEY_BIT(KEY_X), KEY_BIT(KEY_CATALOG)},
     {KEY_BIT(KEY_X), KEY_BIT(KEY_Y), KEY_BIT(KEY_Z)},
     {0, 0, 0}},
    /* serializable, catalog change between reads and commit */
    {{ISO_SERIALIZABLE, ISO_SERIALIZABLE, ISO_SERIALIZABLE},
     {KEY_BIT(KEY_CATALOG), 0, KEY_BIT(KEY_X)},
     {KEY_BIT(KEY_X), KEY_BIT(KEY_CATALOG), KEY_BIT(KEY_Z)},
     {0, 1, 0}},
    /* mixed isolation, one serializable transaction amongst snapshot */
    {{ISO_SERIALIZABLE, ISO_SNAPSHOT, ISO_SNAPSHOT},
     {KEY_BIT(KEY_X), KEY_BIT(KEY_Y), 0},
     {KEY_BIT(KEY_Y), KEY_BIT(KEY_X), KEY_BIT(KEY_Z)},
     {0, 0, 0}},
    /* mixed isolation, checkpoint-path commit */
    {{ISO_SNAPSHOT, ISO_SERIALIZABLE, ISO_SNAPSHOT},
     {KEY_BIT(KEY_Y), KEY_BIT(KEY_X), KEY_BIT(KEY_CATALOG)},
     {KEY_BIT(KEY_X), KEY_BIT(KEY_Y), KEY_BIT(KEY_Z)},
     {0, 1, 0}},
};

typedef struct {
    uint8_t phase[TXN_COUNT];
    uint8_t snapshot_csn[TXN_COUNT];
    uint8_t seen_published_csn[TXN_COUNT];
    uint8_t block_count[TXN_COUNT];
    uint8_t commit_csn[TXN_COUNT];
    uint8_t read_value[TXN_COUNT][KEY_COUNT];
    uint8_t queue[QUEUE_MAX];
    uint8_t queue_len;
    uint8_t batch_txns[QUEUE_MAX];
    uint8_t batch_len;
    uint8_t batch_next;
    uint8_t published_csn;
    uint8_t next_csn;
    uint8_t halted;
    uint8_t leader;
    uint8_t checkpoint_csn;
    uint8_t checkpoint_image;
} model_state;

typedef struct {
    uint8_t kind, txn, blocks;
} model_action;

#define MODEL_NAME       "commit_queue"
#define MODEL_MAX_ACTS   (ACT_COUNT * TXN_COUNT * (BATCH_MAX_BLOCKS + 1))
#define MODEL_MAX_STATES (1u << 21)
#include "state_search.h"

static const model_config *config;

static const char *message_prefix = "published commits are not a prefix of csn order";
static const char *message_csn = "csn numbers are not consecutive";
static const char *message_snap_above = "snapshot above published_csn";
static const char *message_snap_read = "snapshot read differs from the visible version";
static const char *message_ckpt = "checkpoint image is not the commits up to ckpt_csn";
static const char *message_outcome = "outcome reports committed before publication";
static const char *message_serial = "committed history is not serial in csn order";

static const char *const act_names[ACT_COUNT] = {
    "BEGIN",      "COMMIT",       "TAKE",           "ACCEPT",        "ACCEPT_FAIL",
    "END_ACCEPT", "WRITE_LOG_OK", "WRITE_LOG_FAIL", "SYNC_LOG_OK",   "SYNC_LOG_FAIL",
    "PUBLISH",    "CKPT_OK",      "CKPT_FAIL_OLD",  "CKPT_FAIL_NEW", "CHECKPOINT",
};

static int uses_txn(int kind)
{
    return kind == ACT_BEGIN || kind == ACT_COMMIT || kind == ACT_ACCEPT || kind == ACT_ACCEPT_FAIL;
}

static int has_commit_csn(uint8_t phase)
{
    return phase == PHASE_COMMITTING || phase == PHASE_COMMITTED;
}

static uint32_t act_pack(model_action act)
{
    return (uint32_t)act.kind << 16 | (uint32_t)act.txn << 8 | act.blocks;
}

static model_action act_unpack(uint32_t packed)
{
    model_action act = {(uint8_t)(packed >> 16), (uint8_t)(packed >> 8), (uint8_t)packed};
    return act;
}

/* Returns the writer of key visible at snapshot as txn + 1, or 0 if there is none. */
static uint8_t visible_writer(const model_state *state, uint8_t snapshot, int key)
{
    uint8_t best_writer = 0;
    uint8_t best_csn = 0;
    for (int txn = 0; txn < TXN_COUNT; txn++) {
        if (state->phase[txn] == PHASE_COMMITTED && (config->write_keys[txn] & KEY_BIT(key)) &&
            state->commit_csn[txn] <= snapshot && state->commit_csn[txn] > best_csn) {
            best_csn = state->commit_csn[txn];
            best_writer = (uint8_t)(txn + 1);
        }
    }
    return best_writer;
}

static uint8_t checkpoint_image_mask(const model_state *state, uint8_t upto)
{
    uint8_t mask = 0;
    for (int txn = 0; txn < TXN_COUNT; txn++) {
        if (has_commit_csn(state->phase[txn]) && state->commit_csn[txn] >= 1 && state->commit_csn[txn] <= upto) {
            mask = (uint8_t)(mask | (1u << txn));
        }
    }
    return mask;
}

static int conflicts_with_newer_publish(const model_state *state, int txn)
{
    for (int other = 0; other < TXN_COUNT; other++) {
        if (other != txn && state->phase[other] == PHASE_COMMITTED &&
            state->commit_csn[other] > state->snapshot_csn[txn] && state->commit_csn[other] <= state->published_csn &&
            (config->write_keys[other] & config->read_keys[txn])) {
            return 1;
        }
    }
    return 0;
}

static int validates(const model_state *state, int txn)
{
    if (config->isolation[txn] == ISO_SNAPSHOT) {
        return 1;
    }
    for (int other = 0; other < TXN_COUNT; other++) {
        if (other == txn) {
            continue;
        }
        /* Broken rule: validation looks only at published commits, so an entry does not see the earlier entries of its
         * own batch. */
#if CN_MODEL_BROKEN
        int in_scope = state->phase[other] == PHASE_COMMITTED;
#else
        int in_scope = has_commit_csn(state->phase[other]);
#endif
        if (in_scope && state->commit_csn[other] > state->seen_published_csn[txn] &&
            (config->write_keys[other] & config->read_keys[txn])) {
            return 0;
        }
    }
    return 1;
}

static int is_enabled(const model_state *state, model_action act)
{
    int txn = act.txn;
    switch (act.kind) {
    case ACT_BEGIN: return state->phase[txn] == PHASE_NONE;
    case ACT_COMMIT: return state->phase[txn] == PHASE_ACTIVE;
    case ACT_TAKE: return state->leader == LEADER_IDLE && !state->halted && state->queue_len > 0;
    case ACT_ACCEPT:
        return state->leader == LEADER_ACCEPT && state->batch_next < state->batch_len &&
               state->batch_txns[state->batch_next] == txn && validates(state, txn);
    case ACT_ACCEPT_FAIL:
        return state->leader == LEADER_ACCEPT && state->batch_next < state->batch_len &&
               state->batch_txns[state->batch_next] == txn;
    case ACT_END_ACCEPT: return state->leader == LEADER_ACCEPT && state->batch_next == state->batch_len;
    case ACT_WRITE_LOG_OK:
    case ACT_WRITE_LOG_FAIL: return state->leader == LEADER_WRITE_LOG;
    case ACT_SYNC_LOG_OK:
    case ACT_SYNC_LOG_FAIL: return state->leader == LEADER_SYNC_LOG;
    case ACT_PUBLISH: return state->leader == LEADER_PUBLISH;
    case ACT_CKPT_OK:
    case ACT_CKPT_FAIL_OLD:
    case ACT_CKPT_FAIL_NEW: return state->leader == LEADER_CKPT;
    case ACT_CHECKPOINT: return state->leader == LEADER_IDLE && !state->halted;
    default: return 0;
    }
}

static const char *model_apply(const model_state *state, uint32_t packed, model_state *next_state)
{
    model_action act = act_unpack(packed);
    int txn = act.txn;
    *next_state = *state;
    switch (act.kind) {
    case ACT_BEGIN:
        next_state->phase[txn] = PHASE_ACTIVE;
        next_state->snapshot_csn[txn] = state->published_csn;
        for (int key = 0; key < KEY_COUNT; key++) {
            if (config->read_keys[txn] & KEY_BIT(key)) {
                next_state->read_value[txn][key] = visible_writer(state, state->published_csn, key);
            }
        }
        break;
    case ACT_COMMIT:
        next_state->seen_published_csn[txn] = state->published_csn;
        if (state->halted || (config->isolation[txn] == ISO_SERIALIZABLE && conflicts_with_newer_publish(state, txn))) {
            next_state->phase[txn] = PHASE_ABORTED;
            break;
        }
        next_state->block_count[txn] = act.blocks;
        next_state->phase[txn] = PHASE_QUEUED;
        next_state->queue[state->queue_len] = (uint8_t)txn;
        next_state->queue_len = (uint8_t)(state->queue_len + 1);
        break;
    case ACT_TAKE: {
        uint8_t block_total = 0;
        next_state->batch_len = 0;
        while (next_state->queue_len > 0) {
            uint8_t head = next_state->queue[0];
            if (next_state->batch_len > 0 &&
                (config->checkpoint[head] || block_total + next_state->block_count[head] > BATCH_MAX_BLOCKS)) {
                break;
            }
            next_state->batch_txns[next_state->batch_len] = head;
            next_state->batch_len = (uint8_t)(next_state->batch_len + 1);
            block_total = (uint8_t)(block_total + next_state->block_count[head]);
            next_state->phase[head] = PHASE_BATCH;
            for (int i = 0; i + 1 < next_state->queue_len; i++) {
                next_state->queue[i] = next_state->queue[i + 1];
            }
            next_state->queue_len = (uint8_t)(next_state->queue_len - 1);
            if (config->checkpoint[head]) {
                break;
            }
        }
        next_state->leader = LEADER_ACCEPT;
        next_state->batch_next = 0;
        break;
    }
    case ACT_ACCEPT:
        next_state->commit_csn[txn] = state->next_csn;
        next_state->next_csn = (uint8_t)(state->next_csn + 1);
        next_state->phase[txn] = PHASE_COMMITTING;
        next_state->batch_next = (uint8_t)(state->batch_next + 1);
        break;
    case ACT_ACCEPT_FAIL:
        next_state->phase[txn] = PHASE_ABORTED;
        for (int i = state->batch_next; i + 1 < state->batch_len; i++) {
            next_state->batch_txns[i] = state->batch_txns[i + 1];
        }
        next_state->batch_len = (uint8_t)(state->batch_len - 1);
        break;
    case ACT_END_ACCEPT:
        if (state->batch_len == 0) {
            next_state->leader = LEADER_IDLE;
        } else if (config->checkpoint[state->batch_txns[0]]) {
            next_state->leader = LEADER_CKPT;
        } else {
            next_state->leader = LEADER_WRITE_LOG;
        }
        break;
    case ACT_WRITE_LOG_OK: next_state->leader = LEADER_SYNC_LOG; break;
    case ACT_SYNC_LOG_OK: next_state->leader = LEADER_PUBLISH; break;
    case ACT_WRITE_LOG_FAIL:
    case ACT_SYNC_LOG_FAIL:
    case ACT_CKPT_FAIL_OLD:
        next_state->halted = 1;
        next_state->leader = LEADER_IDLE;
        next_state->batch_len = 0;
        next_state->batch_next = 0;
        break;
    case ACT_PUBLISH: {
        uint8_t max_csn = 0;
        for (int i = 0; i < state->batch_len; i++) {
            next_state->phase[state->batch_txns[i]] = PHASE_COMMITTED;
            if (state->commit_csn[state->batch_txns[i]] > max_csn) {
                max_csn = state->commit_csn[state->batch_txns[i]];
            }
        }
        next_state->published_csn = max_csn;
        next_state->batch_len = 0;
        next_state->batch_next = 0;
        next_state->leader = LEADER_IDLE;
        break;
    }
    case ACT_CKPT_OK:
    case ACT_CKPT_FAIL_NEW:
        next_state->checkpoint_csn = state->commit_csn[state->batch_txns[0]];
        next_state->checkpoint_image = checkpoint_image_mask(next_state, next_state->checkpoint_csn);
        if (act.kind == ACT_CKPT_OK) {
            next_state->leader = LEADER_PUBLISH;
        } else {
            next_state->halted = 1;
            next_state->leader = LEADER_IDLE;
            next_state->batch_len = 0;
            next_state->batch_next = 0;
        }
        break;
    case ACT_CHECKPOINT:
        next_state->checkpoint_csn = state->published_csn;
        next_state->checkpoint_image = checkpoint_image_mask(next_state, state->published_csn);
        break;
    default: break;
    }
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *acts, int count)
{
    (void)acts;
    if (count == 0 && !state->halted) {
        for (int txn = 0; txn < TXN_COUNT; txn++) {
            if (state->phase[txn] != PHASE_NONE && state->phase[txn] != PHASE_COMMITTED &&
                state->phase[txn] != PHASE_ABORTED) {
                return "a transaction is stuck: nothing can run and writes did not halt";
            }
        }
    }
    int all_serializable = 1;
    for (int txn = 0; txn < TXN_COUNT; txn++) {
        if (config->isolation[txn] != ISO_SERIALIZABLE) {
            all_serializable = 0;
        }
    }

    int committed_count = 0;
    for (int txn = 0; txn < TXN_COUNT; txn++) {
        if (state->phase[txn] == PHASE_COMMITTED) {
            committed_count++;
            if (state->commit_csn[txn] > state->published_csn) {
                return message_prefix;
            }
        }
    }
    if (committed_count != state->published_csn) {
        return message_prefix;
    }
    for (int csn = 1; csn <= state->published_csn; csn++) {
        int found = 0;
        for (int txn = 0; txn < TXN_COUNT; txn++) {
            if (state->phase[txn] == PHASE_COMMITTED && state->commit_csn[txn] == csn) {
                found = 1;
            }
        }
        if (!found) {
            return message_prefix;
        }
    }

    int assigned_count = 0;
    for (int txn = 0; txn < TXN_COUNT; txn++) {
        if (!has_commit_csn(state->phase[txn])) {
            continue;
        }
        assigned_count++;
        if (state->commit_csn[txn] < 1 || state->commit_csn[txn] >= state->next_csn) {
            return message_csn;
        }
        for (int other = 0; other < txn; other++) {
            if (has_commit_csn(state->phase[other]) && state->commit_csn[other] == state->commit_csn[txn]) {
                return message_csn;
            }
        }
    }
    if (assigned_count != state->next_csn - 1) {
        return message_csn;
    }

    for (int txn = 0; txn < TXN_COUNT; txn++) {
        if (state->phase[txn] == PHASE_NONE) {
            continue;
        }
        if (state->snapshot_csn[txn] > state->published_csn) {
            return message_snap_above;
        }
        for (int key = 0; key < KEY_COUNT; key++) {
            if ((config->read_keys[txn] & KEY_BIT(key)) &&
                state->read_value[txn][key] != visible_writer(state, state->snapshot_csn[txn], key)) {
                return message_snap_read;
            }
        }
    }

    for (int txn = 0; txn < TXN_COUNT; txn++) {
        int want = state->commit_csn[txn] >= 1 && state->commit_csn[txn] <= state->checkpoint_csn;
        int have = (state->checkpoint_image >> txn) & 1;
        if (want != have) {
            return message_ckpt;
        }
    }

    for (int txn = 0; txn < TXN_COUNT; txn++) {
        if (state->phase[txn] == PHASE_COMMITTING && state->commit_csn[txn] <= state->published_csn) {
            return message_outcome;
        }
    }

    if (all_serializable) {
        uint8_t last_writer[KEY_COUNT] = {0};
        for (int csn = 1; csn <= state->published_csn; csn++) {
            for (int txn = 0; txn < TXN_COUNT; txn++) {
                if (state->phase[txn] != PHASE_COMMITTED || state->commit_csn[txn] != csn) {
                    continue;
                }
                for (int key = 0; key < KEY_COUNT; key++) {
                    if ((config->read_keys[txn] & KEY_BIT(key)) && state->read_value[txn][key] != last_writer[key]) {
                        return message_serial;
                    }
                }
                for (int key = 0; key < KEY_COUNT; key++) {
                    if (config->write_keys[txn] & KEY_BIT(key)) {
                        last_writer[key] = (uint8_t)(txn + 1);
                    }
                }
            }
        }
    }
    return NULL;
}

static int model_acts(const model_state *state, uint32_t *acts)
{
    int count = 0;
    for (int kind = 0; kind < ACT_COUNT; kind++) {
        uint8_t txn_max = uses_txn(kind) ? TXN_COUNT : 1;
        uint8_t blocks_min = kind == ACT_COMMIT ? 1 : 0;
        uint8_t blocks_max = kind == ACT_COMMIT ? BATCH_MAX_BLOCKS : 0;
        for (uint8_t txn = 0; txn < txn_max; txn++) {
            for (uint8_t blocks = blocks_min; blocks <= blocks_max; blocks++) {
                model_action act = {(uint8_t)kind, txn, blocks};
                if (is_enabled(state, act)) {
                    acts[count++] = act_pack(act);
                }
            }
        }
    }
    return count;
}

static void model_print(const model_state *before, uint32_t packed)
{
    model_action act = act_unpack(packed);
    (void)before;
    if (act.kind == ACT_COMMIT) {
        printf("COMMIT t%u size %u", act.txn, act.blocks);
    } else if (uses_txn(act.kind)) {
        printf("%s t%u", act_names[act.kind], act.txn);
    } else {
        printf("%s", act_names[act.kind]);
    }
}

int main(void)
{
    model_state init = {.next_csn = 1};
    uint32_t total = 0;
    for (int config_index = 0; config_index < CONFIG_COUNT; config_index++) {
        uint32_t explored = 0;
        config = &configs[config_index];
        int result = search_run(&init, &explored);
        if (result != 0) {
            printf("in configuration %d\n", config_index);
            return result;
        }
        total += explored;
    }
    printf("commit_queue: %u states explored, no violation\n", total);
    return 0;
}
