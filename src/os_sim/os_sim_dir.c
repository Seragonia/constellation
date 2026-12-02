/* Simulated directory handles: files and directories created, listed, published and removed relative to a held
 * directory, never through a link. */
#include "os_sim_internal.h"

// cppcheck-suppress-begin constParameterPointer ; os.h fixes these signatures; the state they change is the node's

static cn_status os_sim_dir_adopt(uint32_t node, os_dir **out)
{
    *out = nullptr;
    if (os_sim.dirs_used == (1u << OS_SIM_DIRS_MAX) - 1) return CN_ERR_BUSY;
    uint32_t index = (uint32_t)__builtin_ctz(~os_sim.dirs_used);
    os_sim.dirs_used |= 1u << index;
    os_sim.dirs[index] = (struct os_dir){.node = node};
    os_sim.dir_cursor[index] = 0;
    os_sim.nodes[node].handles++;
    *out = &os_sim.dirs[index];
    return CN_OK;
}

/* Checks dir and name before a directory-relative call and looks the name up without following it; listed admits
 * every name os_dir_next returns. */
static cn_status os_sim_dir_entry(const os_dir *dir, const char *name, bool listed, struct os_sim_found *found)
{
    found->parent = dir->node;
    found->node = OS_SIM_NONE;
    if (dir->dead) return CN_ERR_IO;
    CN_TRY(os_sim_name_check(name, listed));
    found->node = os_sim_child(dir->node, name, strlen(name));
    memcpy(found->leaf, name, strlen(name) + 1);
    return CN_OK;
}

cn_status os_dir_open(const char *utf8_dir, os_dir **out, struct base_error *error)
{
    *out = nullptr;
    os_sim_step(OS_SIM_KIND_OTHER, 0, true);
    struct os_sim_found found = {0};
    const struct os_sim_fault_slot *fault = os_sim_fault_take(OS_SIM_CALL_OPEN);
    cn_status status = os_sim_fault_status(fault);
    uint32_t mode = os_sim_fault_kind(fault) == OS_SIM_REPLACE ? OS_SIM_WALK_SWAP : 0;
    // The real layer takes a pool slot before it walks, so a full pool answers first.
    if (status == CN_OK && os_sim.dirs_used == (1u << OS_SIM_DIRS_MAX) - 1) status = CN_ERR_BUSY;
    if (status == CN_OK) status = os_sim_walk(utf8_dir, mode, &found);
    if (status == CN_OK && found.node == OS_SIM_NONE) status = CN_ERR_NOT_FOUND;
    if (status == CN_OK && os_sim.nodes[found.node].kind != OS_SIM_DIR) status = CN_ERR_ARGUMENT;
    if (status == CN_OK) status = os_sim_dir_adopt(found.node, out);
    if (status != CN_OK) return os_sim_error(error, status, utf8_dir);
    return CN_OK;
}

cn_status os_dir_canonical(const os_dir *dir, char *out, uint32_t cap)
{
    if (cap != 0) out[0] = 0;
    os_sim_step(OS_SIM_KIND_OTHER, dir->node, true);
    if (dir->dead) return CN_ERR_IO;
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    return os_sim_canonical(dir->node, out, cap);
}

static cn_status os_sim_dir_file(const os_dir *dir, const char *name, uint32_t flags, bool create, os_file **out,
                                 struct base_error *error)
{
    *out = nullptr;
    os_sim_step(OS_SIM_KIND_OTHER, flags, true);
    CN_ASSERT((flags & (OS_DIRECT | OS_TEMP)) == 0);
    struct os_sim_found found = {0};
    cn_status status = os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_OPEN));
    if (status == CN_OK && os_sim.files_used == UINT64_MAX) status = CN_ERR_BUSY;
    if (status == CN_OK) status = os_sim_dir_entry(dir, name, false, &found);
    if (status == CN_OK) status = os_sim_file_place(&found, flags, create);
    // Only a created file has the delete access a publish renames it through.
    if (status == CN_OK) status = os_sim_file_adopt(found.node, flags, create, out);
    if (status != CN_OK) return os_sim_error(error, status, name);
    return CN_OK;
}

cn_status os_dir_create_file(const os_dir *dir, const char *name, uint32_t flags, os_file **out,
                             struct base_error *error)
{
    return os_sim_dir_file(dir, name, flags, true, out, error);
}

cn_status os_dir_open_file(const os_dir *dir, const char *name, uint32_t flags, os_file **out, struct base_error *error)
{
    return os_sim_dir_file(dir, name, flags, false, out, error);
}

cn_status os_dir_entry_identity(const os_dir *dir, const char *name, os_file_id *out)
{
    *out = (os_file_id){0};
    os_sim_step(OS_SIM_KIND_OTHER, dir->node, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_PROBE)));
    struct os_sim_found found = {0};
    CN_TRY(os_sim_dir_entry(dir, name, true, &found));
    if (found.node == OS_SIM_NONE) return CN_ERR_NOT_FOUND;
    os_sim_identity(found.node, out);
    return CN_OK;
}

cn_status os_dir_publish(const os_dir *dir, os_file *staged, const char *final_name, bool *published)
{
    *published = false;
    os_sim_step(OS_SIM_KIND_OTHER, dir->node, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_NAME)));
    struct os_sim_found found = {0};
    CN_TRY(os_sim_dir_entry(dir, final_name, false, &found));
    if (staged->dead) return CN_ERR_IO;
    if (!staged->renamable) return CN_ERR_FILE_ACCESS_DENIED; // opened without delete access
    // Its own name, in any case, is no other file: the rename succeeds and may change the case.
    if (found.node != OS_SIM_NONE && found.node != staged->node) return CN_ERR_FILE_EXISTS;
    struct os_sim_node *file = &os_sim.nodes[staged->node];
    if (file->volume != os_sim.nodes[dir->node].volume) return CN_ERR_IO;
    if (os_sim.disk_used >= os_sim.disk_limit) return CN_ERR_DISK_FULL; // the new entry may need index space
    file->parent = dir->node;
    memcpy(file->name, found.leaf, OS_SIM_NAME);
    file->name_durable = false;
    *published = true;
    // The rename is done; the directory flush is a separate sync call that may fail or be cut by a crash.
    os_sim_step(OS_SIM_KIND_SYNC, dir->node, true);
    const struct os_sim_fault_slot *fault = os_sim_fault_take(OS_SIM_CALL_SYNC);
    if (dir->dead) return CN_ERR_IO;
    CN_TRY(os_sim_fault_status(fault));
    uint8_t fault_kind = os_sim_fault_kind(fault);
    // A failed or lying flush leaves the new name to the crash policy.
    if (fault_kind == OS_SIM_SYNC_DROP || fault_kind == OS_SIM_SYNC_PARTIAL) return fault->status;
    if (fault_kind != OS_SIM_SYNC_LIE) os_sim_dir_flush(dir->node);
    return CN_OK;
}

cn_status os_dir_create_dir(const os_dir *parent, const char *name, os_dir **out, struct base_error *error)
{
    *out = nullptr;
    os_sim_step(OS_SIM_KIND_OTHER, parent->node, true);
    struct os_sim_found found = {0};
    cn_status status = os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_OPEN));
    if (status == CN_OK && os_sim.dirs_used == (1u << OS_SIM_DIRS_MAX) - 1) status = CN_ERR_BUSY;
    if (status == CN_OK) status = os_sim_dir_entry(parent, name, false, &found);
    if (status == CN_OK && found.node != OS_SIM_NONE) status = CN_ERR_FILE_EXISTS;
    if (status == CN_OK)
        status = os_sim_node_create(OS_SIM_DIR, parent->node, os_sim.nodes[parent->node].volume, name, &found.node);
    if (status == CN_OK) status = os_sim_dir_adopt(found.node, out);
    if (status != CN_OK) return os_sim_error(error, status, name);
    return CN_OK;
}

cn_status os_dir_open_dir(const os_dir *parent, const char *name, os_dir **out)
{
    *out = nullptr;
    os_sim_step(OS_SIM_KIND_OTHER, parent->node, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_OPEN)));
    if (os_sim.dirs_used == (1u << OS_SIM_DIRS_MAX) - 1) return CN_ERR_BUSY;
    struct os_sim_found found = {0};
    CN_TRY(os_sim_dir_entry(parent, name, false, &found));
    if (found.node == OS_SIM_NONE) return CN_ERR_NOT_FOUND;
    uint8_t kind = os_sim.nodes[found.node].kind;
    // A link to a file opens as no directory; a link to a directory opens, then is refused as a link.
    if (kind == OS_SIM_LINK) return os_sim.nodes[found.node].to_file ? CN_ERR_ARGUMENT : CN_ERR_FILE_ACCESS_DENIED;
    if (kind != OS_SIM_DIR) return CN_ERR_ARGUMENT;
    return os_sim_dir_adopt(found.node, out);
}

cn_status os_dir_next(const os_dir *dir, bool restart, char *name, uint32_t cap, bool *is_dir)
{
    *is_dir = false;
    os_sim_step(OS_SIM_KIND_OTHER, dir->node, true);
    if (cap < OS_DIR_NAME_BYTES) return CN_ERR_ARGUMENT;
    name[0] = 0;
    if (dir->dead) return CN_ERR_IO;
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_INFO)));
    uint32_t *cursor = &os_sim.dir_cursor[(uint32_t)(dir - os_sim.dirs)];
    if (restart) *cursor = 0;
    for (; *cursor < OS_SIM_NODES; (*cursor)++) {
        const struct os_sim_node *entry = &os_sim.nodes[*cursor];
        if (entry->kind == OS_SIM_FREE || entry->parent != dir->node) continue;
        size_t len = strlen(entry->name);
        if (len + 1 > cap) return CN_ERR_ARGUMENT;
        memcpy(name, entry->name, len + 1);
        *is_dir = entry->kind == OS_SIM_DIR || (entry->kind == OS_SIM_LINK && !entry->to_file);
        (*cursor)++;
        return CN_OK;
    }
    return CN_EOF;
}

/* Whether a handle on node refuses its removal: none shares deletion, but share modes bind only handles with data or
 * delete access, which every directory handle has and a file handle held for its lock alone lacks. */
static bool os_sim_held(const struct os_sim_node *node)
{
    return node->kind == OS_SIM_DIR ? node->handles != 0 : node->readers + node->writers + node->deleters != 0;
}

cn_status os_dir_remove(const os_dir *dir, const char *name)
{
    os_sim_step(OS_SIM_KIND_OTHER, dir->node, true);
    CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_NAME)));
    struct os_sim_found found = {0};
    CN_TRY(os_sim_dir_entry(dir, name, true, &found));
    if (found.node == OS_SIM_NONE) return CN_ERR_NOT_FOUND;
    // A holder refuses the removal before emptiness is checked.
    if (os_sim_held(&os_sim.nodes[found.node])) return CN_ERR_LOCKED;
    for (uint32_t i = 0; i < OS_SIM_NODES; i++)
        if (os_sim.nodes[i].kind != OS_SIM_FREE && os_sim.nodes[i].parent == found.node) return CN_ERR_BUSY;
    os_sim_node_remove(found.node);
    return CN_OK;
}

/* Levels below dir of node, or OS_SIM_NONE when node is not inside dir. */
static uint32_t os_sim_level(uint32_t node, uint32_t dir)
{
    uint32_t level = 0;
    for (uint32_t at = node; at != OS_SIM_NONE; at = os_sim.nodes[at].parent) {
        if (at == dir) return level;
        level++;
    }
    return OS_SIM_NONE;
}

cn_status os_dir_clear(const os_dir *dir)
{
    os_sim_step(OS_SIM_KIND_OTHER, dir->node, true);
    if (dir->dead) return CN_ERR_IO;
    static uint32_t children[OS_SIM_NODES];
    // Each pass removes the entries inside dir that hold nothing, so a directory goes once it is empty.
    for (;;) {
        memset(children, 0, sizeof(children));
        for (uint32_t i = 0; i < OS_SIM_NODES; i++)
            if (os_sim.nodes[i].kind != OS_SIM_FREE && os_sim.nodes[i].parent != OS_SIM_NONE)
                children[os_sim.nodes[i].parent]++;
        bool found = false;
        for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
            uint32_t level =
                os_sim.nodes[i].kind == OS_SIM_FREE || i == dir->node ? OS_SIM_NONE : os_sim_level(i, dir->node);
            if (level == OS_SIM_NONE) continue;
            // The real walk refuses to descend into a directory past its depth, even an empty one.
            if (level > OS_SIM_CLEAR_DEPTH && os_sim.nodes[i].kind == OS_SIM_DIR) return CN_ERR_ARGUMENT;
            found = true;
            if (children[i] != 0) continue;
            CN_TRY(os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_NAME)));
            // Opening a held entry, or any directory on the way to it, for removal is refused.
            for (uint32_t at = i; at != dir->node; at = os_sim.nodes[at].parent)
                if (os_sim_held(&os_sim.nodes[at])) return CN_ERR_LOCKED;
            os_sim_node_remove(i);
        }
        if (!found) return CN_OK;
    }
}

void os_dir_close(os_dir *dir)
{
    if (dir == nullptr) return;
    os_sim_step(OS_SIM_KIND_OTHER, dir->node, true);
    if (!dir->dead) os_sim.nodes[dir->node].handles--;
    os_sim.dirs_used &= ~(1u << (uint32_t)(dir - os_sim.dirs));
}
// cppcheck-suppress-end constParameterPointer
