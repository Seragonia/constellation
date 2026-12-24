/* Simulated files: opening with share-mode locks and the buffered fallback, size, sync, and synchronous transfers. */
#include "os_sim_internal.h"

enum { OS_SIM_SYNC_IO_MAX = 65536, OS_SIM_ALIGN_MIN = 4096 };

cn_status os_sim_file_place(struct os_sim_found *found, uint32_t flags, bool create)
{
    if (!create) {
        if (found->node == OS_SIM_NONE) return CN_ERR_NOT_FOUND;
        return os_sim.nodes[found->node].kind == OS_SIM_FILE ? CN_OK : CN_ERR_FILE_ACCESS_DENIED;
    }
    if (found->node != OS_SIM_NONE) return CN_ERR_FILE_EXISTS;
    CN_TRY(
        os_sim_node_create(OS_SIM_FILE, found->parent, os_sim.nodes[found->parent].volume, found->leaf, &found->node));
    CN_ASSERT(found->node < OS_SIM_NODES);
    os_sim.nodes[found->node].temp = (flags & OS_TEMP) != 0;
    return CN_OK;
}

/* A temp file loses its name with its last handle, even with requests in flight. A file without a name is freed once
 * neither handles nor requests hold it. */
void os_sim_file_release(uint32_t node)
{
    struct os_sim_node *entry = &os_sim.nodes[node];
    if (entry->handles != 0) return;
    if (entry->temp) {
        // Delete on close is a removal like any other: until the directory is flushed, a crash may bring the file back.
        entry->temp = false;
        os_sim_node_remove(node);
    } else if (entry->requests == 0 && entry->parent == OS_SIM_NONE && !entry->removed) {
        os_sim_node_free(node);
    }
}

cn_status os_sim_file_adopt(uint32_t node, uint32_t flags, bool renamable, os_file **out)
{
    *out = nullptr;
    struct os_sim_node *entry = &os_sim.nodes[node];
    bool readable = (flags & OS_READ) != 0, writable = (flags & OS_WRITE) != 0;
    // Windows share modes bind only handles with data access: the new handle must allow every open access, and every
    // open handle must allow the new one. No open shares deletion, so a handle with delete access excludes all others.
    bool data = readable || writable || renamable;
    bool share_read = !data || (flags & (OS_TEMP | OS_LOCK_EXCLUSIVE)) == 0;
    bool share_write = share_read && (!data || (flags & OS_LOCK_SHARED) == 0);
    if (flags & OS_LOCK_DATABASE) share_read = false;
    if (data && ((readable && entry->deny_read != 0) || (writable && entry->deny_write != 0) ||
                 (!share_read && entry->readers != 0) || (!share_write && entry->writers != 0) || entry->deleters != 0))
        return CN_ERR_LOCKED;
    CN_ASSERT(os_sim.files_used != UINT64_MAX); // the caller checked for a slot before creating anything
    uint32_t index = (uint32_t)__builtin_ctzll(~os_sim.files_used);
    os_sim.files_used |= 1ull << index;
    const struct os_sim_volume *volume = &os_sim.volumes[entry->volume].config;
    bool overlapped = (flags & (OS_DIRECT | OS_TEMP)) != 0;
    bool temp = (flags & OS_TEMP) != 0;
    uint32_t sector = temp ? volume->logical_sector : volume->physical_sector;
    uint32_t align = sector > OS_SIM_ALIGN_MIN ? sector : OS_SIM_ALIGN_MIN;
    os_sim.files[index] = (struct os_file){
        .node = node,
        .align = overlapped ? align : 0,
        .readable = readable,
        .writable = writable,
        .deny_read = !share_read,
        .deny_write = !share_write,
        .direct = (flags & OS_DIRECT) != 0 && !volume->direct_refused,
        .overlapped = overlapped,
        .renamable = renamable,
        .temp = temp,
    };
    entry->handles++;
    entry->readers += readable;
    entry->writers += writable;
    entry->deleters += renamable;
    entry->deny_read += !share_read;
    entry->deny_write += !share_write;
    *out = &os_sim.files[index];
    return CN_OK;
}

/* Gives back the handle of file, without the os call that a close makes. */
static void os_sim_file_drop(os_file *file)
{
    if (!file->dead) {
        struct os_sim_node *entry = &os_sim.nodes[file->node];
        entry->handles--;
        entry->readers -= file->readable;
        entry->writers -= file->writable;
        entry->deleters -= file->renamable;
        entry->deny_read -= file->deny_read;
        entry->deny_write -= file->deny_write;
        os_sim_file_release(file->node);
    }
    os_sim.files_used &= ~(1ull << (uint32_t)(file - os_sim.files));
}

void os_pool_source(const struct os_block_source *source)
{
    // The simulated file and directory tables have a fixed size and never grow, so no block is taken from a source.
    (void)source;
}

cn_status os_file_open(const char *utf8_path, uint32_t flags, os_file **out, struct base_error *error)
{
    *out = nullptr;
    os_sim_step(OS_SIM_KIND_OTHER, flags, true);
    // A statement's file is read-only and is never shown in an error. os_sim holds no file that is not regular.
    bool regular = (flags & OS_REGULAR) != 0;
    if (regular && (flags & ~(OS_READ | OS_REGULAR | OS_NO_FOLLOW)) != 0)
        return os_sim_error(error, CN_ERR_ARGUMENT, nullptr);
    struct os_sim_found found = {0};
    const struct os_sim_fault_slot *fault = os_sim_fault_take(OS_SIM_CALL_OPEN);
    cn_status status = os_sim_fault_status(fault);
    if (status == CN_OK && os_sim.files_used == UINT64_MAX) status = CN_ERR_BUSY;
    bool create = (flags & (OS_CREATE_NEW | OS_TEMP)) != 0;
    uint32_t mode = (flags & OS_NO_FOLLOW) != 0 ? OS_SIM_WALK_NO_FOLLOW : 0;
    if (create) mode |= OS_SIM_WALK_CREATE;
    if (os_sim_fault_kind(fault) == OS_SIM_REPLACE) mode |= OS_SIM_WALK_SWAP;
    if (status == CN_OK) status = os_sim_walk(utf8_path, mode, &found);
    if (status == CN_OK) status = os_sim_file_place(&found, flags, create);
    if (status == CN_OK) status = os_sim_file_adopt(found.node, flags, (flags & OS_TEMP) != 0, out);
    if (status == CN_OK && (flags & (OS_DIRECT | OS_TEMP)) != 0) {
        // The handle joins the completion port. When it cannot, the file that the open created goes with it.
        status = os_sim_fault_status(os_sim_fault_take(OS_SIM_CALL_PORT));
        if (status != CN_OK) {
            os_sim.nodes[found.node].temp |= create;
            os_sim_file_drop(*out);
            *out = nullptr;
        }
    }
    if (status != CN_OK) return os_sim_error(error, status, regular ? nullptr : utf8_path);
    return CN_OK;
}

void os_file_close(os_file *file)
{
    if (file == nullptr) return;
    os_sim_step(OS_SIM_KIND_OTHER, file->node, true);
    os_sim_file_drop(file);
}

/* The status of a metadata query on file: CN_ERR_IO after a crash, otherwise what an armed fault says. */
static cn_status os_sim_query(const os_file *file, uint32_t call_class)
{
    if (file->dead) return CN_ERR_IO;
    cn_status status = os_sim_fault_status(os_sim_fault_take(call_class));
    return file->dead ? CN_ERR_IO : status; // a crash fault kills the handle while it is taken
}

cn_status os_file_identity(os_file *file, os_file_id *out)
{
    *out = (os_file_id){0};
    os_sim_step(OS_SIM_KIND_OTHER, file->node, true);
    CN_TRY(os_sim_query(file, OS_SIM_CALL_INFO));
    os_sim_identity(file->node, out);
    return CN_OK;
}

cn_status os_file_under(os_file *file, const char *dir_canonical, uint32_t len, bool *under)
{
    *under = false;
    os_sim_step(OS_SIM_KIND_OTHER, file->node, true);
    CN_TRY(os_sim_query(file, OS_SIM_CALL_INFO));
    if (len == 0 || base_utf8_check((const uint8_t *)dir_canonical, len) != len) return CN_ERR_ARGUMENT;
    char *path = os_sim.scratch[0];
    CN_TRY(os_sim_canonical(file->node, path, OS_SIM_PATH));
    size_t chars = strlen(path);
    *under =
        chars > len && memcmp(path, dir_canonical, len) == 0 && (dir_canonical[len - 1] == '\\' || path[len] == '\\');
    return CN_OK;
}

cn_status os_file_size(os_file *file, uint64_t *out)
{
    *out = 0;
    os_sim_step(OS_SIM_KIND_OTHER, file->node, true);
    CN_TRY(os_sim_query(file, OS_SIM_CALL_INFO));
    *out = os_sim.nodes[file->node].size;
    return CN_OK;
}

/* Whether growth more bytes fit under the disk limit. */
static bool os_sim_room(uint64_t growth)
{
    uint64_t used = 0;
    return !ckd_add(&used, os_sim.disk_used, growth) && used <= os_sim.disk_limit;
}

static cn_status os_sim_file_resized(uint32_t node, uint64_t new_size)
{
    struct os_sim_node *entry = &os_sim.nodes[node];
    if (new_size < entry->size) CN_TRY(os_sim_store_shrink(node, new_size));
    os_sim.disk_used = os_sim.disk_used - entry->size + new_size;
    entry->size = new_size;
    return CN_OK;
}

cn_status os_file_resize(os_file *file, uint64_t new_size)
{
    os_sim_step(OS_SIM_KIND_OTHER, new_size, true);
    if (new_size > INT64_MAX) return CN_ERR_ARGUMENT;
    if (!os_sim.nodes[file->node].temp && new_size > os_sim.resize_peak) os_sim.resize_peak = new_size;
    CN_TRY(os_sim_query(file, OS_SIM_CALL_RESIZE));
    if (!file->writable || new_size > OS_SIM_FILE_MAX) return CN_ERR_IO;
    uint64_t size = os_sim.nodes[file->node].size;
    if (new_size > size && !os_sim_room(new_size - size)) return CN_ERR_DISK_FULL;
    return os_sim_file_resized(file->node, new_size);
}

cn_status os_sim_file_write(uint32_t node, uint64_t offset, const void *src, uint32_t len)
{
    const struct os_sim_node *entry = &os_sim.nodes[node];
    uint64_t end = 0;
    if (ckd_add(&end, offset, len) || end > OS_SIM_FILE_MAX) return CN_ERR_IO;
    uint64_t growth = end > entry->size ? end - entry->size : 0;
    if (!os_sim_room(growth)) return CN_ERR_DISK_FULL;
    // Copy-on-write file systems need new space even to overwrite in place.
    if (os_sim.volumes[entry->volume].config.overwrite_unsafe && os_sim.disk_used >= os_sim.disk_limit)
        return CN_ERR_DISK_FULL;
    cn_status status = os_sim_store_write(node, offset, src, len, ++os_sim.write_seq);
    if (status != CN_OK) {
        // Taking back the pieces past the end needs no new space, because the bytes there already read as zeros.
        cn_status undone = os_sim_store_shrink(node, entry->size);
        CN_ASSERT(undone == CN_OK);
        return status;
    }
    return growth == 0 ? CN_OK : os_sim_file_resized(node, end);
}

/* os_file_sync; *settled says whether the flush really wrote, which a lying one did not. */
static cn_status os_sim_file_flush(os_file *file, bool *settled)
{
    *settled = false;
    os_sim_step(OS_SIM_KIND_SYNC, file->node, true);
    if (file->dead) return CN_ERR_IO;
    const struct os_sim_fault_slot *fault = os_sim_fault_take(OS_SIM_CALL_SYNC);
    if (file->dead || !file->writable) return CN_ERR_IO; // a flush needs write access
    CN_TRY(os_sim_fault_status(fault));
    uint8_t fault_kind = os_sim_fault_kind(fault);
    if (fault_kind == OS_SIM_SYNC_LIE) return CN_OK;
    if (fault_kind == OS_SIM_SYNC_PARTIAL || fault_kind == OS_SIM_SYNC_DROP) {
        os_sim_store_sync(file->node, fault_kind == OS_SIM_SYNC_DROP ? OS_SIM_SETTLE_DROP : OS_SIM_SETTLE_SOME);
        return fault->status;
    }
    struct os_sim_node *entry = &os_sim.nodes[file->node];
    os_sim_store_sync(file->node, OS_SIM_SETTLE_ALL);
    entry->durable_size = entry->size;
    *settled = true;
    return CN_OK;
}

bool os_sim_locked(const os_file *file, uint64_t offset, uint32_t bytes)
{
    if (os_sim.nodes[file->node].writers < 2) return false;
    for (uint64_t used = os_sim.files_used; used; used &= used - 1) {
        const os_file *other = &os_sim.files[__builtin_ctzll(used)];
        if (other != file && !other->dead && other->node == file->node && other->lock_end > offset &&
            other->lock_start < offset + bytes)
            return true;
    }
    return false;
}

cn_status os_file_lock_range(os_file *file, uint32_t offset, uint32_t bytes)
{
    if (file->dead) return CN_ERR_IO;
    if (os_sim_locked(file, offset, bytes)) return CN_ERR_LOCKED;
    CN_ASSERT(file->lock_end == 0 || file->lock_end == offset);
    if (!file->lock_end) file->lock_start = offset;
    file->lock_end = (uint64_t)offset + bytes;
    return CN_OK;
}

cn_status os_file_sync(os_file *file)
{
    bool settled = false;
    return os_sim_file_flush(file, &settled);
}

os_file *os_file_log_writer(os_file *file)
{
    os_file *writer = nullptr;
    if (!file->direct || file->renamable || os_sim.files_used == UINT64_MAX ||
        os_sim_file_adopt(file->node, OS_WRITE | OS_DIRECT, false, &writer) != CN_OK)
        return file;
    writer->write_through = true;
    return writer;
}

cn_status os_file_io_geometry(os_file *file, uint32_t *logical_sector, uint32_t *physical_sector, bool *direct)
{
    *logical_sector = 0;
    *physical_sector = 0;
    *direct = false;
    os_sim_step(OS_SIM_KIND_OTHER, file->node, true);
    CN_TRY(os_sim_query(file, OS_SIM_CALL_INFO));
    const struct os_sim_volume *volume = &os_sim.volumes[os_sim.nodes[file->node].volume].config;
    *logical_sector = volume->logical_sector;
    *physical_sector = file->temp ? volume->logical_sector : volume->physical_sector;
    *direct = file->direct;
    return CN_OK;
}

cn_status os_file_overwrite_ok(os_file *file, bool *safe)
{
    *safe = false;
    os_sim_step(OS_SIM_KIND_OTHER, file->node, true);
    CN_TRY(os_sim_query(file, OS_SIM_CALL_INFO));
    *safe = !os_sim.volumes[os_sim.nodes[file->node].volume].config.overwrite_unsafe;
    return CN_OK;
}

bool os_file_created_since_boot(os_file *)
{
    return true;
}

cn_status os_file_create_durable(os_file *file, const char *utf8_path, bool *verified)
{
    *verified = false;
    os_file_id named, opened;
    CN_TRY(os_path_identity(utf8_path, &named));
    if (file->dead) return CN_ERR_IO; // the handle's own identity query fails after a crash
    os_sim_identity(file->node, &opened);
    if (memcmp(&named, &opened, sizeof(named)) != 0) return CN_ERR_ARGUMENT;
    // On Windows, the file's own flush carries its name, so only a flush that really wrote makes the name durable.
    bool settled = false;
    CN_TRY(os_sim_file_flush(file, &settled));
    if (settled) os_sim_make_durable(file->node);
    // Simulated volumes are NTFS, which the real layer verifies; a lying flush cannot be told from a real one there.
    *verified = true;
    return CN_OK;
}

/* Bytes a faulted transfer of len moves. */
static uint32_t os_sim_moved(const struct os_sim_fault_slot *fault, uint32_t len)
{
    uint8_t kind = os_sim_fault_kind(fault);
    if (kind == OS_SIM_ZERO) return 0;
    if (kind == OS_SIM_SHORT) return len / 2 / OS_SIM_SECTOR * OS_SIM_SECTOR;
    return len;
}

cn_status os_file_read_at(os_file *file, uint64_t offset, void *buf, uint32_t len, uint32_t *done)
{
    *done = 0;
    os_sim_step(OS_SIM_KIND_READ, offset, true);
    CN_ASSERT(!file->overlapped && len <= OS_SIM_SYNC_IO_MAX);
    // The real layer refuses a range past the largest file before any call reaches Windows.
    if (file->dead || !file->readable || !os_sim_in_range(offset, len)) return CN_ERR_IO;
    const struct os_sim_fault_slot *fault = os_sim_fault_take(OS_SIM_CALL_READ);
    if (file->dead) return CN_ERR_IO;
    CN_TRY(os_sim_fault_status(fault));
    uint64_t size = os_sim.nodes[file->node].size;
    uint32_t want = os_sim_moved(fault, len);
    uint32_t got = offset >= size ? 0 : (size - offset < want ? (uint32_t)(size - offset) : want);
    if (!os_sim_store_read(file->node, offset, buf, got)) return CN_ERR_IO;
    if (os_sim_fault_kind(fault) == OS_SIM_FLIP && got != 0)
        ((uint8_t *)buf)[os_sim_random() % got] ^= (uint8_t)(1u << (os_sim_random() % 8));
    *done = got;
    return CN_OK;
}

cn_status os_file_write_at(os_file *file, uint64_t offset, const void *buf, uint32_t len)
{
    os_sim_step(OS_SIM_KIND_WRITE, offset, true);
    CN_ASSERT(!file->overlapped && len <= OS_SIM_SYNC_IO_MAX);
    if (file->dead || !file->writable || !os_sim_in_range(offset, len)) return CN_ERR_IO;
    if (os_sim_locked(file, offset, len)) return CN_ERR_LOCKED;
    const struct os_sim_fault_slot *fault = os_sim_fault_take(OS_SIM_CALL_WRITE);
    if (file->dead) return CN_ERR_IO;
    CN_TRY(os_sim_fault_status(fault));
    uint8_t fault_kind = os_sim_fault_kind(fault);
    if (fault_kind == OS_SIM_LOST) return CN_OK;
    uint64_t target = fault_kind == OS_SIM_MISDIRECT ? offset + len : offset;
    uint32_t put = os_sim_moved(fault, len);
    CN_TRY(os_sim_file_write(file->node, target, buf, put));
    return put == len ? CN_OK : CN_ERR_IO;
}
