/* Statement failure, abort-only transactions, status and recovery. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { OP_PUT = 1, OP_ADD = 2 };

enum { STMT_READ, STMT_PUT1, STMT_PUT2, STMT_PUT_TWICE, STMT_ADD1, STMT_ADD_TWICE, STMT_KIND_COUNT };

static const uint8_t stmt_write_count[STMT_KIND_COUNT] = {0, 1, 1, 2, 1, 2};
static const uint8_t stmt_op[STMT_KIND_COUNT][2] = {{0, 0},           {OP_PUT, 0}, {OP_PUT, 0},
                                                    {OP_PUT, OP_PUT}, {OP_ADD, 0}, {OP_ADD, OP_ADD}};
static const uint8_t stmt_val[STMT_KIND_COUNT][2] = {{0, 0}, {1, 0}, {2, 0}, {1, 2}, {1, 0}, {1, 1}};

enum {
    ACTION_BEGIN_SMALL,
    ACTION_BEGIN_BIG,
    ACTION_STMT_BEGIN,
    ACTION_APPEND = ACTION_STMT_BEGIN + STMT_KIND_COUNT,
    ACTION_INSTALL,
    ACTION_STMT_FAIL,
    ACTION_STMT_END,
    ACTION_COMMIT,
    ACTION_ROLLBACK,
    ACTION_CHECKPOINT,
    ACTION_CRASH,
    ACTION_REPLAY_STEP,
    ACTION_REPAIR,
    ACTION_COUNT
};

static const char *const action_name[ACTION_COUNT] = {"begin small",     "begin big",
                                                      "stmt begin read", "stmt begin put1",
                                                      "stmt begin put2", "stmt begin put twice",
                                                      "stmt begin add1", "stmt begin add twice",
                                                      "append",          "install",
                                                      "stmt fail",       "stmt end",
                                                      "commit",          "rollback",
                                                      "checkpoint",      "crash",
                                                      "replay step",     "repair"};

typedef struct {
    uint8_t txns_begun, checkpoint_put_value, checkpoint_add_total, visible_put_value, visible_add_total,
        committed_put_value, committed_add_total, recovering, replay_pos, replayed_put_value, replayed_add_total;
    /* the running transaction, cleared as one block */
    uint8_t txn_active, txn_is_big, txn_abort_only, stmt_open, stmt_count, stmt_kind, stmt_pos, stmt_stage, stmt_wrote;
    uint8_t stmt_put_values[2], stmt_add_deltas[2], txn_record_count, txn_record_op[4], txn_record_val[4],
        txn_put_value, txn_add_count;
    /* the log, cleared as one block */
    uint8_t log_entry_count, log_entry_len[2], log_entry_op[2][4], log_entry_val[2][4];
} model_state;

#define MODEL_NAME       "statement_abort"
#define MODEL_MAX_ACTS   ACTION_COUNT
#define MODEL_MAX_STATES (1u << 22)
#include "state_search.h"

static void apply_record(uint8_t *put_value, uint8_t *add_total, uint8_t record_op, uint8_t value)
{
    if (record_op == OP_PUT)
        *put_value = value;
    else
        *add_total = (uint8_t)(*add_total + value);
}

static void clear_tx(model_state *state)
{
    memset(&state->txn_active, 0, offsetof(model_state, log_entry_count) - offsetof(model_state, txn_active));
}

static void clear_log(model_state *state)
{
    memset(&state->log_entry_count, 0, sizeof *state - offsetof(model_state, log_entry_count));
}

/* Returns true when the action is enabled, and writes the successor state to next. */
static bool step(const model_state *current, uint32_t action, model_state *next)
{
    *next = *current;

    if (action == ACTION_BEGIN_SMALL || action == ACTION_BEGIN_BIG) {
        if (current->recovering || current->txn_active || current->txns_begun >= 2) return false;
        next->txns_begun = (uint8_t)(current->txns_begun + 1);
        next->txn_active = 1;
        next->txn_is_big = (uint8_t)(action == ACTION_BEGIN_BIG);
        return true;
    }

    if (action < ACTION_APPEND) { /* the statement-begin actions, one per statement kind */
        if (!current->txn_active || current->stmt_open || current->stmt_count >= 2 || current->txn_abort_only)
            return false;
        next->stmt_open = 1;
        next->stmt_kind = (uint8_t)(action - ACTION_STMT_BEGIN);
        next->stmt_count = (uint8_t)(current->stmt_count + 1);
        return true;
    }

    if (action == ACTION_APPEND) {
        if (!current->stmt_open || current->stmt_stage != 0 ||
            current->stmt_pos >= stmt_write_count[current->stmt_kind])
            return false;
        next->txn_record_op[current->txn_record_count] = stmt_op[current->stmt_kind][current->stmt_pos];
        next->txn_record_val[current->txn_record_count] = stmt_val[current->stmt_kind][current->stmt_pos];
        next->txn_record_count = (uint8_t)(current->txn_record_count + 1);
        next->stmt_stage = 1;
        next->stmt_wrote = 1;
        return true;
    }

    if (action == ACTION_INSTALL) {
        if (!current->stmt_open || current->stmt_stage != 1) return false;
        uint8_t stmt_index = (uint8_t)(current->stmt_count - 1);
        uint8_t record_op = stmt_op[current->stmt_kind][current->stmt_pos];
        uint8_t value = stmt_val[current->stmt_kind][current->stmt_pos];
        if (record_op == OP_PUT)
            next->stmt_put_values[stmt_index] = value;
        else
            next->stmt_add_deltas[stmt_index] = (uint8_t)(current->stmt_add_deltas[stmt_index] + value);
        next->stmt_stage = 0;
        next->stmt_pos = (uint8_t)(current->stmt_pos + 1);
        return true;
    }

    if (action == ACTION_STMT_FAIL) {
        if (!current->stmt_open) return false;
        next->stmt_open = 0;
        next->stmt_kind = 0;
        next->stmt_pos = 0;
        next->stmt_stage = 0;
        next->stmt_wrote = 0;
#if !CN_MODEL_BROKEN /* broken: a failed statement that wrote leaves its transaction usable */
        if (current->stmt_wrote) next->txn_abort_only = 1;
#endif
        return true;
    }

    if (action == ACTION_STMT_END) {
        if (!current->stmt_open || current->stmt_pos != stmt_write_count[current->stmt_kind]) return false;
        for (uint8_t i = 0; i < stmt_write_count[current->stmt_kind]; i++) {
            if (stmt_op[current->stmt_kind][i] == OP_PUT)
                next->txn_put_value = stmt_val[current->stmt_kind][i];
            else
                next->txn_add_count = (uint8_t)(next->txn_add_count + 1);
        }
        next->stmt_open = 0;
        next->stmt_kind = 0;
        next->stmt_pos = 0;
        next->stmt_stage = 0;
        next->stmt_wrote = 0;
        return true;
    }

    if (action == ACTION_COMMIT) {
        if (!current->txn_active || current->stmt_open || current->txn_abort_only) return false;
        uint8_t new_put_value = current->visible_put_value;
        uint8_t new_add_total =
            (uint8_t)(current->visible_add_total + current->stmt_add_deltas[0] + current->stmt_add_deltas[1]);
        if (current->stmt_put_values[1] != 0)
            new_put_value = current->stmt_put_values[1];
        else if (current->stmt_put_values[0] != 0)
            new_put_value = current->stmt_put_values[0];
        if (current->txn_is_big) {
            /* Transactions past BATCH_PAYLOAD_MAX take the checkpoint path, so their records are not logged. */
            next->checkpoint_put_value = new_put_value;
            next->checkpoint_add_total = new_add_total;
            clear_log(next);
        } else {
            uint8_t entry = current->log_entry_count;
            next->log_entry_len[entry] = current->txn_record_count;
            memcpy(next->log_entry_op[entry], current->txn_record_op, sizeof current->txn_record_op);
            memcpy(next->log_entry_val[entry], current->txn_record_val, sizeof current->txn_record_val);
            next->log_entry_count = (uint8_t)(entry + 1);
        }
        next->visible_put_value = new_put_value;
        next->visible_add_total = new_add_total;
        if (current->txn_put_value != 0) next->committed_put_value = current->txn_put_value;
        next->committed_add_total = (uint8_t)(current->committed_add_total + current->txn_add_count);
        clear_tx(next);
        return true;
    }

    if (action == ACTION_ROLLBACK) {
        if (!current->txn_active || current->stmt_open) return false;
        clear_tx(next);
        return true;
    }

    if (action == ACTION_CHECKPOINT) {
        if (current->recovering || current->stmt_open) return false;
        next->checkpoint_put_value = current->visible_put_value;
        next->checkpoint_add_total = current->visible_add_total;
        clear_log(next);
        return true;
    }

    if (action == ACTION_CRASH) {
        clear_tx(next);
        next->visible_put_value = 0;
        next->visible_add_total = 0;
        next->recovering = 1;
        next->replay_pos = 0;
        next->replayed_put_value = current->checkpoint_put_value;
        next->replayed_add_total = current->checkpoint_add_total;
        return true;
    }

    if (action == ACTION_REPLAY_STEP) {
        if (!current->recovering || current->replay_pos >= current->log_entry_count) return false;
        for (uint8_t j = 0; j < current->log_entry_len[current->replay_pos]; j++)
            apply_record(&next->replayed_put_value, &next->replayed_add_total,
                         current->log_entry_op[current->replay_pos][j], current->log_entry_val[current->replay_pos][j]);
        next->replay_pos = (uint8_t)(current->replay_pos + 1);
        return true;
    }

    if (action == ACTION_REPAIR) {
        if (!current->recovering || current->replay_pos != current->log_entry_count) return false;
        next->checkpoint_put_value = current->replayed_put_value;
        next->checkpoint_add_total = current->replayed_add_total;
        next->visible_put_value = next->checkpoint_put_value;
        next->visible_add_total = next->checkpoint_add_total;
        clear_log(next);
        next->replay_pos = 0;
        next->replayed_put_value = 0;
        next->replayed_add_total = 0;
        next->recovering = 0;
        return true;
    }

    return false;
}

static int model_acts(const model_state *state, uint32_t *actions)
{
    int n = 0;
    model_state next;
    for (uint32_t action = 0; action < ACTION_COUNT; action++)
        if (step(state, action, &next)) actions[n++] = action;
    return n;
}

static const char *model_apply(const model_state *state, uint32_t action, model_state *out)
{
    step(state, action, out);
    return NULL;
}

static const char *model_check(const model_state *state, const uint32_t *, int)
{
    uint8_t replay_put_value = state->checkpoint_put_value;
    uint8_t replay_add_total = state->checkpoint_add_total;
    for (uint8_t i = 0; i < state->log_entry_count; i++)
        for (uint8_t j = 0; j < state->log_entry_len[i]; j++)
            apply_record(&replay_put_value, &replay_add_total, state->log_entry_op[i][j], state->log_entry_val[i][j]);
    if (replay_put_value != state->committed_put_value || replay_add_total != state->committed_add_total)
        return "the durable image plus the log does not replay to the committed values";
    if (!state->recovering && (state->visible_put_value != state->committed_put_value ||
                               state->visible_add_total != state->committed_add_total))
        return "the visible values differ from the committed values";
    return NULL;
}

static void model_print(const model_state *, uint32_t action)
{
    printf("%s", action_name[action]);
}

int main(void)
{
    model_state initial = {0};
    uint32_t n = 0;
    int result = search_run(&initial, &n);
    if (result == 0) printf("statement_abort: %u states explored, no violation\n", n);
    return result;
}
