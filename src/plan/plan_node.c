/* Plan nodes and effects, Eager placement, validation, and the EXPLAIN rows. */
#include "plan_internal.h"

#include "pc.h"

#include <string.h>

static const char *const plan_op_names[PLAN_OP_COUNT] = {
    [PLAN_OP_ARGUMENT] = "Argument",
    [PLAN_OP_VALUES] = "Values",
    [PLAN_OP_SCAN] = "Scan",
    [PLAN_OP_SEEK] = "Seek",
    [PLAN_OP_PROCEDURE_CALL] = "ProcedureCall",
    [PLAN_OP_EXPAND] = "Expand",
    [PLAN_OP_PATH_SEARCH] = "PathSearch",
    [PLAN_OP_FILTER] = "Filter",
    [PLAN_OP_PROJECT] = "Project",
    [PLAN_OP_UNWIND] = "Unwind",
    [PLAN_OP_LIMIT] = "Limit",
    [PLAN_OP_DISTINCT] = "Distinct",
    [PLAN_OP_SORT] = "Sort",
    [PLAN_OP_TOP_K] = "TopK",
    [PLAN_OP_JOIN] = "Join",
    [PLAN_OP_APPLY] = "Apply",
    [PLAN_OP_UNION] = "Union",
    [PLAN_OP_MINUS] = "Minus",
    [PLAN_OP_AGGREGATE] = "Aggregate",
    [PLAN_OP_EAGER] = "Eager",
    [PLAN_OP_REPEAT] = "Repeat",
    [PLAN_OP_SIDE_EFFECT] = "SideEffect",
    [PLAN_OP_BARRIER] = "Barrier",
    [PLAN_OP_UNIQUE_RELS] = "UniqueRels",
    [PLAN_OP_CREATE] = "Create",
    [PLAN_OP_SET_PROPERTY] = "SetProperty",
    [PLAN_OP_SET_LABELS] = "SetLabels",
    [PLAN_OP_REMOVE_PROPERTY] = "RemoveProperty",
    [PLAN_OP_REMOVE_LABELS] = "RemoveLabels",
    [PLAN_OP_DELETE] = "Delete",
    [PLAN_OP_MERGE] = "Merge",
    [PLAN_OP_UPDATE_QUADS] = "UpdateQuads",
    [PLAN_OP_LOAD] = "Load",
    [PLAN_OP_COPY_FROM] = "CopyFrom",
    [PLAN_OP_CATALOG] = "Catalog",
    [PLAN_OP_RESULT] = "Result",
    [PLAN_OP_CONSTRUCT_GRAPH] = "ConstructGraph",
    [PLAN_OP_CONSTRUCT_TREE] = "ConstructTree",
    [PLAN_OP_EXPLAIN] = "Explain",
    [PLAN_OP_PROFILE] = "Profile",
    [PLAN_OP_EXPAND_INTO] = "ExpandInto",
    [PLAN_OP_MULTIWAY_EXPAND] = "MultiwayExpand",
    [PLAN_OP_ANALYZE] = "Analyze",
    [PLAN_OP_ALGORITHM] = "Algorithm",
    [PLAN_OP_AGG_FANOUT] = "AggFanout",
    [PLAN_OP_HASH_AGG] = "HashAggregate",
    [PLAN_OP_HASH_DISTINCT] = "HashDistinct",
    [PLAN_OP_HASH_JOIN] = "HashJoin",
    [PLAN_OP_FILE_WRITE] = "FileWrite",
    [PLAN_OP_PARQUET_TRANSPOSE] = "ParquetTranspose",
    [PLAN_OP_PARQUET_WRITE] = "ParquetWrite",
};

static const char *const plan_eager_texts[] = {
    "",
    "a later operator reads what the write below writes",
    "the write reads what it writes",
    "a read below the write could see its writes of later rows",
    "a limit above the write must not truncate it",
    "a later union branch reads what this branch writes",
};

/* The number of children allowed per operator: [min, max]. UINT32_MAX means no upper bound. */
static void plan_arity(uint16_t oper, uint32_t *min, uint32_t *max)
{
    *min = 1;
    *max = 1;
    switch (oper) {
    case PLAN_OP_ARGUMENT:
    case PLAN_OP_VALUES:
        *min = 0;
        *max = 0;
        break;
    case PLAN_OP_SCAN:
    case PLAN_OP_SEEK:
    case PLAN_OP_PROCEDURE_CALL:
    case PLAN_OP_LOAD:
    case PLAN_OP_COPY_FROM:
    case PLAN_OP_CATALOG: *min = 0; break;
    case PLAN_OP_JOIN:
    case PLAN_OP_HASH_JOIN:
    case PLAN_OP_APPLY:
    case PLAN_OP_MINUS:
        *min = 2;
        *max = 2;
        break;
    case PLAN_OP_UNION:
        *min = 2;
        *max = UINT32_MAX;
        break;
    case PLAN_OP_REPEAT: *max = 2; break;
    case PLAN_OP_PROJECT:
    case PLAN_OP_PATH_SEARCH: *max = UINT32_MAX; break; // its input, then the inline sub-plans of its expressions
    default: break;
    }
}

static bool plan_is_barrier(uint16_t oper)
{
    return oper == PLAN_OP_EAGER || oper == PLAN_OP_SORT || oper == PLAN_OP_AGGREGATE || oper == PLAN_OP_TOP_K ||
           oper == PLAN_OP_HASH_AGG || oper == PLAN_OP_HASH_DISTINCT;
}

cn_status plan_node_pin(struct plan_arena *arena, plan_ref ref, struct plan_node **out)
{
    return plan_arena_pin(arena, ref, (void **)out);
}

void plan_node_unpin(struct plan_arena *arena, plan_ref ref)
{
    plan_arena_unpin(arena, ref);
}

static cn_status plan_node_read(struct plan_arena *arena, plan_ref ref, struct plan_node *copy)
{
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(arena, ref, &node));
    *copy = *node;
    plan_node_unpin(arena, ref);
    return CN_OK;
}

static cn_status plan_node_write(struct plan_arena *arena, plan_ref ref, const struct plan_node *copy)
{
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(arena, ref, &node));
    *node = *copy;
    plan_node_unpin(arena, ref);
    return CN_OK;
}

cn_status plan_node_new(struct plan_arena *arena, uint16_t oper, plan_ref *out)
{
    CN_ASSERT(oper >= PLAN_OP_ARGUMENT && oper < PLAN_OP_COUNT);
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(arena, sizeof(struct plan_node), &ref));
    struct plan_node node = {.op = oper};
    CN_TRY(plan_node_write(arena, ref, &node));
    *out = ref;
    return CN_OK;
}

cn_status plan_node_child_add(struct plan_arena *arena, plan_ref parent, plan_ref child)
{
    struct plan_node node;
    CN_TRY(plan_node_read(arena, parent, &node));
    CN_TRY(plan_list_append(arena, &node.children, child));
    CN_ASSERT(node.child_count < UINT32_MAX);
    node.child_count++;
    // Only the two fields that this call owns are written back.
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(arena, parent, &pinned));
    pinned->children = node.children;
    pinned->child_count = node.child_count;
    plan_node_unpin(arena, parent);
    return CN_OK;
}

static struct plan_effects *plan_effects_of(struct plan_node *node, bool write)
{
    return write ? &node->writes : &node->reads;
}

cn_status plan_effect_add(struct plan_arena *arena, plan_ref ref, bool write, uint8_t kind, uint64_t id)
{
    CN_ASSERT(kind >= PLAN_EFFECT_LABEL && kind <= PLAN_EFFECT_ANY);
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(arena, ref, &node));
    struct plan_effects *set = plan_effects_of(node, write);
    for (uint32_t i = 0; i < 2; i++) {
        if (set->inline_entries[i].kind == 0) {
            set->inline_entries[i] = (struct plan_effect){.kind = kind, .id = id};
            plan_node_unpin(arena, ref);
            return CN_OK;
        }
    }
    plan_ref overflow = set->overflow;
    plan_node_unpin(arena, ref);
    plan_ref entry = 0;
    CN_TRY(plan_arena_alloc(arena, sizeof(struct plan_effect), &entry));
    struct plan_effect *slot = nullptr;
    CN_TRY(plan_arena_pin(arena, entry, (void **)&slot));
    *slot = (struct plan_effect){.kind = kind, .id = id};
    plan_arena_unpin(arena, entry);
    CN_TRY(plan_list_append(arena, &overflow, entry));
    CN_TRY(plan_node_pin(arena, ref, &node));
    plan_effects_of(node, write)->overflow = overflow;
    plan_node_unpin(arena, ref);
    return CN_OK;
}

cn_status plan_effect_count(struct plan_arena *arena, const struct plan_effects *set, uint64_t *count)
{
    CN_TRY(plan_list_count(arena, set->overflow, count));
    for (uint32_t i = 0; i < 2; i++) *count += set->inline_entries[i].kind != 0;
    return CN_OK;
}

cn_status plan_effect_at(struct plan_arena *arena, const struct plan_effects *set, uint64_t idx,
                         struct plan_effect *out)
{
    uint64_t inline_used = (set->inline_entries[0].kind != 0) + (uint64_t)(set->inline_entries[1].kind != 0);
    if (idx < inline_used) {
        *out = set->inline_entries[idx];
        return CN_OK;
    }
    plan_ref entry = 0;
    CN_TRY(plan_list_get(arena, set->overflow, idx - inline_used, &entry));
    void *bytes = nullptr;
    CN_TRY(plan_arena_pin(arena, entry, &bytes));
    memcpy(out, bytes, sizeof *out);
    plan_arena_unpin(arena, entry);
    return CN_OK;
}

static bool plan_effects_meet(const struct plan_effect *lhs, const struct plan_effect *rhs)
{
    if (lhs->kind == PLAN_EFFECT_ANY || rhs->kind == PLAN_EFFECT_ANY) return true;
    return lhs->kind == rhs->kind && (lhs->id == rhs->id || lhs->id == PLAN_ID_ANY || rhs->id == PLAN_ID_ANY);
}

/* Whether node reader's read set meets node writer's write set. */
static cn_status plan_conflict(struct plan_arena *arena, const struct plan_node *reader, const struct plan_node *writer,
                               bool *out)
{
    *out = false;
    uint64_t reads = 0, writes = 0;
    CN_TRY(plan_effect_count(arena, &reader->reads, &reads));
    CN_TRY(plan_effect_count(arena, &writer->writes, &writes));
    for (uint64_t i = 0; i < reads && !*out; i++) {
        struct plan_effect read;
        CN_TRY(plan_effect_at(arena, &reader->reads, i, &read));
        for (uint64_t j = 0; j < writes && !*out; j++) {
            struct plan_effect written;
            CN_TRY(plan_effect_at(arena, &writer->writes, j, &written));
            *out = plan_effects_meet(&read, &written);
        }
    }
    return CN_OK;
}

/* The tree in preorder: each record names its node, the position of its parent plus one, its place among the children
 * of the parent, and the size of its subtree. */
struct plan_walk_rec {
    plan_ref ref;
    uint64_t parent_plus1;
    uint64_t size;
    uint32_t child_pos;
    uint32_t depth;
};

struct plan_walk {
    struct pc_array recs;
    uint64_t count;
};

struct plan_walk_frame {
    plan_ref ref;
    uint64_t parent_plus1;
    uint32_t child_pos;
    uint32_t depth;
};

static cn_status plan_walk_build(struct plan_arena *arena, plan_ref root, struct plan_walk *walk)
{
    struct run_ctx *ctx = plan_state(arena)->ctx;
    walk->count = 0;
    CN_TRY(pc_array_open(&walk->recs, ctx, sizeof(struct plan_walk_rec), 0));
    struct pc_stack stack = {0};
    cn_status status = pc_stack_open(&stack, ctx, sizeof(struct plan_walk_frame));
    struct plan_walk_frame frame = {.ref = root};
    if (status == CN_OK) status = pc_stack_push(&stack, &frame);
    while (status == CN_OK) {
        status = pc_stack_pop(&stack, &frame);
        if (status == CN_EOF) {
            status = CN_OK;
            break;
        }
        struct plan_node node = {0};
        if (status == CN_OK) status = plan_node_read(arena, frame.ref, &node);
        struct plan_walk_rec rec = {frame.ref, frame.parent_plus1, 1, frame.child_pos, frame.depth};
        if (status == CN_OK) status = pc_array_set(&walk->recs, walk->count, &rec);
        uint64_t self = ++walk->count;
        // Children are pushed last first, so they come off the stack in order.
        for (uint64_t i = node.child_count; i > 0 && status == CN_OK; i--) {
            struct plan_walk_frame child = {
                .parent_plus1 = self, .child_pos = (uint32_t)(i - 1), .depth = frame.depth + 1};
            status = plan_list_get(arena, node.children, i - 1, &child.ref);
            if (status == CN_OK) status = pc_stack_push(&stack, &child);
        }
    }
    pc_stack_close(&stack);
    // Subtree sizes: every record adds its size to its parent, children before parents.
    for (uint64_t i = walk->count; i > 1 && status == CN_OK; i--) {
        struct plan_walk_rec rec = {0}, parent = {0};
        status = pc_array_get(&walk->recs, i - 1, &rec);
        if (status == CN_OK) status = pc_array_get(&walk->recs, rec.parent_plus1 - 1, &parent);
        parent.size += rec.size;
        if (status == CN_OK) status = pc_array_set(&walk->recs, rec.parent_plus1 - 1, &parent);
    }
    if (status != CN_OK) pc_array_close(&walk->recs);
    return status;
}

static cn_status plan_walk_get(struct plan_walk *walk, uint64_t idx, struct plan_walk_rec *rec)
{
    return pc_array_get(&walk->recs, idx, rec);
}

/* An Eager to insert between parent and its child at child_pos. */
struct plan_eager_site {
    plan_ref parent;
    uint64_t child_pos;
    uint64_t reason;
};

/* Whether a node in preorder [from, end) of the walk, outside the subtrees of barriers, reads what writer writes. */
static cn_status plan_range_reads(struct plan_arena *arena, struct plan_walk *walk, uint64_t from, uint64_t end,
                                  const struct plan_node *writer, bool *out)
{
    *out = false;
    for (uint64_t i = from; i < end && !*out;) {
        struct plan_walk_rec rec;
        CN_TRY(plan_walk_get(walk, i, &rec));
        struct plan_node node;
        CN_TRY(plan_node_read(arena, rec.ref, &node));
        if (plan_is_barrier(node.op)) {
            i += rec.size;
            continue;
        }
        CN_TRY(plan_conflict(arena, &node, writer, out));
        i++;
    }
    return CN_OK;
}

/* The preorder position of the child at child_pos of the record at position. */
static cn_status plan_child_position(struct plan_walk *walk, uint64_t position, uint32_t child_pos, uint64_t *out)
{
    uint64_t pos = position + 1;
    for (uint32_t k = 0; k < child_pos; k++) {
        struct plan_walk_rec rec;
        CN_TRY(plan_walk_get(walk, pos, &rec));
        pos += rec.size;
    }
    *out = pos;
    return CN_OK;
}

static cn_status plan_eager_sites(struct plan_arena *arena, struct plan_walk *walk, uint64_t write_index,
                                  struct pc_stack *sites)
{
    struct plan_walk_rec rec;
    CN_TRY(plan_walk_get(walk, write_index, &rec));
    struct plan_node writer;
    CN_TRY(plan_node_read(arena, rec.ref, &writer));
    uint64_t writes = 0;
    CN_TRY(plan_effect_count(arena, &writer.writes, &writes));
    if (writes == 0) return CN_OK;

    // Rule 2: the write's own expressions read what it writes. Rule 3: a read below it in its pipeline.
    bool hit = false;
    if (writer.child_count > 0) {
        bool reads_through = writer.op == PLAN_OP_MERGE || writer.row_order == PLAN_ROW_ORDER_SEQUENCE;
        if (!reads_through) CN_TRY(plan_conflict(arena, &writer, &writer, &hit));
        uint64_t reason = PLAN_EAGER_READS_OWN_WRITE;
        if (!hit) {
            CN_TRY(plan_range_reads(arena, walk, write_index + 1, write_index + rec.size, &writer, &hit));
            reason = PLAN_EAGER_HALLOWEEN;
        }
        if (hit) {
            struct plan_eager_site site = {rec.ref, 0, reason};
            CN_TRY(pc_stack_push(sites, &site));
        }
    }

    // Rules 1, 3 for Apply, and 4, 5: walk up, past every barrier that separates the write from what is running after
    // it.
    struct plan_walk_rec child = rec;
    bool above_done = false, blocked = false, cut = false;
    while (child.parent_plus1 != 0) {
        uint64_t parent_at = child.parent_plus1 - 1;
        struct plan_walk_rec parent_rec;
        CN_TRY(plan_walk_get(walk, parent_at, &parent_rec));
        struct plan_node parent;
        CN_TRY(plan_node_read(arena, parent_rec.ref, &parent));
        if (parent.op == PLAN_OP_EAGER || parent.op == PLAN_OP_BARRIER) cut = true;
        // A blocking operator consumes all its input but does not publish buffered index changes.
        if (plan_is_barrier(parent.op)) blocked = true;
        // Neither reaches past the sub-plan or branch it is in: the next outer row, round or branch writes again.
        const bool again = parent.op == PLAN_OP_UNION ||
                           ((parent.op == PLAN_OP_APPLY || parent.op == PLAN_OP_REPEAT) && child.child_pos == 1);
        const bool held = cut || (blocked && parent.op != PLAN_OP_PROCEDURE_CALL);
        if (again) above_done = blocked = cut = false;
        if (held && (!again || parent.op == PLAN_OP_UNION)) {
            child = parent_rec;
            continue;
        }
        if (parent.op == PLAN_OP_APPLY) {
            // The other side runs interleaved with this one. An Eager on the outer input separates them.
            uint64_t other = 0;
            CN_TRY(plan_child_position(walk, parent_at, child.child_pos == 0 ? 1 : 0, &other));
            struct plan_walk_rec other_rec;
            CN_TRY(plan_walk_get(walk, other, &other_rec));
            CN_TRY(plan_range_reads(arena, walk, other, other + other_rec.size, &writer, &hit));
            if (hit) {
                uint64_t reason = child.child_pos == 0 ? PLAN_EAGER_LATER_READ : PLAN_EAGER_HALLOWEEN;
                struct plan_eager_site site = {parent_rec.ref, 0, reason};
                CN_TRY(pc_stack_push(sites, &site));
                if (child.child_pos == 0) cut = true;
            }
        } else if (parent.op == PLAN_OP_UNION) {
            uint64_t next = 0;
            CN_TRY(plan_child_position(walk, parent_at, child.child_pos, &next));
            struct plan_walk_rec branch;
            CN_TRY(plan_walk_get(walk, next, &branch));
            next += branch.size;
            CN_TRY(plan_range_reads(arena, walk, next, parent_at + parent_rec.size, &writer, &hit));
            if (hit) {
                struct plan_eager_site site = {parent_rec.ref, child.child_pos, PLAN_EAGER_UNION_ORDER};
                CN_TRY(pc_stack_push(sites, &site));
            }
            if (!(parent.flags & PLAN_NODE_ORDERED_BRANCHES)) {
                parent.flags |= PLAN_NODE_ORDERED_BRANCHES;
                struct plan_node *pinned = nullptr;
                CN_TRY(plan_node_pin(arena, parent_rec.ref, &pinned));
                pinned->flags |= PLAN_NODE_ORDERED_BRANCHES;
                plan_node_unpin(arena, parent_rec.ref);
            }
        } else if (!above_done) {
            // The Eager goes right below the operator that must not run early, so writes below share it.
            bool reads = false;
            CN_TRY(plan_conflict(arena, &parent, &writer, &reads));
            uint64_t reason = reads ? PLAN_EAGER_LATER_READ : parent.op == PLAN_OP_LIMIT ? PLAN_EAGER_TRUNCATION : 0;
            if (reason != 0) {
                struct plan_eager_site site = {parent_rec.ref, child.child_pos, reason};
                CN_TRY(pc_stack_push(sites, &site));
                above_done = true;
            }
        }
        child = parent_rec;
    }
    return CN_OK;
}

static cn_status plan_eager_insert(struct plan_arena *arena, const struct plan_eager_site *site)
{
    struct plan_node parent;
    CN_TRY(plan_node_read(arena, site->parent, &parent));
    plan_ref child = 0;
    CN_TRY(plan_list_get(arena, parent.children, site->child_pos, &child));
    struct plan_node child_node;
    CN_TRY(plan_node_read(arena, child, &child_node));
    if (child_node.op == PLAN_OP_EAGER) return CN_OK;
    plan_ref eager = 0;
    CN_TRY(plan_node_new(arena, PLAN_OP_EAGER, &eager));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(arena, eager, &pinned));
    pinned->eager_reason = (uint8_t)site->reason;
    pinned->columns = child_node.columns; // a stage cut passes its input's row through
    plan_node_unpin(arena, eager);
    CN_TRY(plan_node_child_add(arena, eager, child));
    return plan_list_set(arena, parent.children, site->child_pos, eager);
}

cn_status plan_place_eager(struct plan_arena *arena, plan_ref root)
{
    struct run_ctx *ctx = plan_state(arena)->ctx;
    struct plan_walk walk = {0};
    CN_TRY(plan_walk_build(arena, root, &walk));
    struct pc_stack sites = {0};
    cn_status status = pc_stack_open(&sites, ctx, sizeof(struct plan_eager_site));
    for (uint64_t write_index = 0; write_index < walk.count && status == CN_OK; write_index++)
        status = plan_eager_sites(arena, &walk, write_index, &sites);
    pc_array_close(&walk.recs);
    while (status == CN_OK) {
        struct plan_eager_site site;
        status = pc_stack_pop(&sites, &site);
        if (status == CN_EOF) {
            status = CN_OK;
            break;
        }
        if (status == CN_OK) status = plan_eager_insert(arena, &site);
    }
    pc_stack_close(&sites);
    return status;
}

/* Whether node may have no output columns. This is an operator that can add none (an Argument with no caller, an empty
 * Values, Project, Aggregate, Union or Result, a Catalog, or a procedure without outputs), or any operator over an
 * empty row. */
static cn_status plan_may_be_empty(struct plan_arena *arena, const struct plan_node *node, bool *out)
{
    *out = node->op == PLAN_OP_ARGUMENT || node->op == PLAN_OP_VALUES || node->op == PLAN_OP_PROJECT ||
           node->op == PLAN_OP_AGGREGATE || node->op == PLAN_OP_UNION || node->op == PLAN_OP_RESULT ||
           node->op == PLAN_OP_CATALOG || node->op == PLAN_OP_PROCEDURE_CALL;
    if (*out || node->child_count == 0) return CN_OK;
    plan_ref child = 0;
    struct plan_node input;
    CN_TRY(plan_list_get(arena, node->children, 0, &child));
    CN_TRY(plan_node_read(arena, child, &input));
    *out = input.columns == 0;
    return CN_OK;
}

cn_status plan_validate(struct plan_arena *arena, plan_ref root, struct base_error *err)
{
    struct plan_arena_state *state = plan_state(arena);
    state->readonly_root = 0;
    state->readonly = 0;
    struct plan_walk walk = {0};
    CN_TRY(plan_walk_build(arena, root, &walk));
    cn_status status = CN_OK;
    bool writes_any = false, columns_any = false;
    uint16_t root_op = 0, bare_op = 0;
    for (uint64_t i = 0; i < walk.count && status == CN_OK; i++) {
        struct plan_walk_rec rec;
        struct plan_node node;
        status = plan_walk_get(&walk, i, &rec);
        if (status == CN_OK) status = plan_node_read(arena, rec.ref, &node);
        if (status != CN_OK) break;
        if (i == 0) root_op = node.op;
        uint32_t min = 0, max = 0;
        plan_arity(node.op, &min, &max);
        if (node.op < PLAN_OP_ARGUMENT || node.op >= PLAN_OP_COUNT || node.child_count < min ||
            node.child_count > max) {
            status = base_error_set(err, CN_ERR_INTERNAL, node.op, "plan operator with a wrong number of inputs");
            break;
        }
        bool empty_ok = true;
        columns_any = columns_any || node.columns != 0;
        if (node.columns == 0 && bare_op == 0) status = plan_may_be_empty(arena, &node, &empty_ok);
        if (status != CN_OK) break;
        if (!empty_ok) bare_op = node.op;
        uint64_t writes = 0;
        status = plan_effect_count(arena, &node.writes, &writes);
        writes_any = writes_any || writes != 0;
    }
    pc_array_close(&walk.recs);
    // A plan built by hand for a test may have no columns at all; one that has columns has them on every node.
    if (status == CN_OK && columns_any && bare_op != 0)
        status = base_error_set(err, CN_ERR_INTERNAL, bare_op, "plan operator with no output columns");
    if (status != CN_OK) return status;
    state->readonly_root = root;
    state->readonly = !writes_any || root_op == PLAN_OP_EXPLAIN;
    return CN_OK;
}

bool plan_readonly(struct plan_arena *arena, plan_ref root)
{
    const struct plan_arena_state *state = plan_state(arena);
    return root != 0 && state->readonly_root == root && state->readonly != 0;
}

static cn_slice plan_text(const char *text)
{
    return (cn_slice){(const uint8_t *)text, strlen(text)};
}

cn_status plan_explain(struct plan_arena *arena, plan_ref root, plan_ref stage_list,
                       cn_status (*emit)(void *ctx, const struct plan_explain_row *), void *ctx)
{
    struct plan_walk walk = {0};
    uint64_t n_staged = 0, staged = 0;
    CN_TRY(plan_list_count(arena, stage_list, &n_staged));
    CN_TRY(plan_walk_build(arena, root, &walk));
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < walk.count && status == CN_OK; i++) {
        struct plan_walk_rec rec;
        struct plan_node node;
        status = plan_walk_get(&walk, i, &rec);
        if (status == CN_OK) status = plan_node_read(arena, rec.ref, &node);
        if (status != CN_OK) break;
        struct plan_explain_row row = {.id = i,
                                       .parent = rec.parent_plus1 - 1,
                                       .depth = rec.depth,
                                       .stage = UINT32_MAX,
                                       .op = node.op,
                                       .eager_reason = node.eager_reason,
                                       .row_order = node.row_order,
                                       .null_target = node.null_target,
                                       .join_kind = node.join_kind,
                                       .node = rec.ref};
        uint64_t writes = 0;
        status = plan_effect_count(arena, &node.writes, &writes);
        row.writes = writes > UINT32_MAX ? UINT32_MAX : (uint32_t)writes;
        // The stages cover the chain from the root, which is the first nodes of the walk except its Eager and Barrier
        // cuts. The nodes of a sub-plan have no stage.
        if (status == CN_OK && staged < n_staged && node.op != PLAN_OP_EAGER && node.op != PLAN_OP_BARRIER) {
            plan_ref stage = 0;
            status = plan_list_get(arena, stage_list, staged++, &stage);
            row.stage = stage > UINT32_MAX ? UINT32_MAX : (uint32_t)stage;
        }
        if (status == CN_OK && node.physical != 0) {
            struct plan_physical physical;
            void *bytes = nullptr;
            status = plan_arena_pin(arena, node.physical, &bytes);
            if (status == CN_OK) {
                memcpy(&physical, bytes, sizeof physical);
                plan_arena_unpin(arena, node.physical);
                row.card = physical.card;
                row.pages = physical.pages;
                row.temp_bytes = physical.temp_bytes;
                row.min_slabs = physical.min_slabs;
                row.stats_used = physical.stats_used;
            }
        }
        if (status != CN_OK) break;
        row.op_name =
            plan_text(node.op < PLAN_OP_COUNT && plan_op_names[node.op] != nullptr ? plan_op_names[node.op] : "");
        row.eager_text =
            plan_text(plan_eager_texts[node.eager_reason <= PLAN_EAGER_UNION_ORDER ? node.eager_reason : 0]);
        status = emit(ctx, &row);
    }
    pc_array_close(&walk.recs);
    return status;
}

cn_status plan_sem_set(struct plan_arena *arena, const struct plan_sem *sem)
{
    struct plan_arena_state *state = plan_state(arena);
    if (state->sem == 0) CN_TRY(plan_arena_alloc(arena, sizeof *sem, &state->sem));
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, state->sem, &ptr));
    memcpy(ptr, sem, sizeof *sem);
    plan_arena_unpin(arena, state->sem);
    return CN_OK;
}

cn_status plan_sem_get(struct plan_arena *arena, struct plan_sem *out)
{
    const struct plan_arena_state *state = plan_state(arena);
    *out = (struct plan_sem){0};
    if (state->sem == 0) return CN_OK;
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, state->sem, &ptr));
    memcpy(out, ptr, sizeof *out);
    plan_arena_unpin(arena, state->sem);
    return CN_OK;
}
