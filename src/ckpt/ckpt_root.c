/* The two root slots: transfers, the open's probe, creation, and R1 to R4 of recovery. Only creation, from the worker's
 * scratch, and the checkpoint task and the open, from group buffer 0, write a slot. */
#include "ckpt_internal.h"
#include "sm.h"

#include <stdio.h>

static const uint64_t slot_offset[2] = {FMT_SLOT_A_OFFSET, FMT_SLOT_B_OFFSET};

cn_status ckpt_slot_bytes(os_file *file, uint32_t *out)
{
    uint32_t logical = 0, physical = 0;
    bool direct = false;
    CN_TRY(os_file_io_geometry(file, &logical, &physical, &direct));
    if (physical > FMT_SLOT_SPAN) return CN_ERR_UNSUPPORTED_DEVICE;
    *out = physical > FMT_ROOT_BYTES ? physical : FMT_ROOT_BYTES;
    return CN_OK;
}

static cn_status slot_write(struct sch *sch, os_file *file, uint8_t slot, uint8_t *buf, uint32_t slot_bytes)
{
    os_io req = {.file = file, .offset = slot_offset[slot], .buf = buf, .len = slot_bytes, .op = OS_IO_WRITE};
    os_io *one = &req;
    CN_TRY(os_io_submit(&one, 1));
    sch_wait_io(sch, &req);
    if (req.status == CN_OK && req.done_len != slot_bytes) return CN_ERR_IO;
    return req.status;
}

/* R2's read of one slot, tried twice; *unreadable when both fail. A slot that starts past the end of the file holds
 * zeros, as a crash during creation can leave it, and one the end cuts holds the bytes before the end. */
static void slot_load(struct sch *sch, os_file *file, uint8_t slot, uint64_t file_size, uint8_t *buf,
                      uint32_t slot_bytes, bool *unreadable)
{
    *unreadable = false;
    memset(buf, 0, slot_bytes);
    if (slot_offset[slot] >= file_size) return;
    uint64_t want = file_size - slot_offset[slot] < slot_bytes ? file_size - slot_offset[slot] : slot_bytes;
    for (uint32_t attempt = 0; attempt < 2; attempt++) {
        os_io req = {.file = file, .offset = slot_offset[slot], .buf = buf, .len = slot_bytes, .op = OS_IO_READ};
        os_io *one = &req;
        if (os_io_submit(&one, 1) != CN_OK) continue;
        sch_wait_io(sch, &req);
        if ((req.status == CN_OK || req.status == CN_ERR_CORRUPT_TRUNCATED) && req.done_len == want) {
            memset(buf + want, 0, slot_bytes - want);
            return;
        }
    }
    *unreadable = true;
}

cn_status ckpt_probe(struct sch *sch, os_file *file, uint8_t db_id[16], bool *restart)
{
    uint8_t *buf = sch_worker_scratch(sch, SCH_SCRATCH_DECODE).ptr;
    uint64_t size = 0;
    uint32_t slot_bytes = 0;
    *restart = false;
    CN_TRY(os_file_size(file, &size));
    CN_TRY(ckpt_slot_bytes(file, &slot_bytes));
    bool found = false, unreadable = false, marked = false, zero = size <= slot_bytes;
    for (uint8_t slot = 0; slot < 2; slot++) {
        bool failed = false;
        slot_load(sch, file, slot, size, buf, slot_bytes, &failed);
        unreadable = unreadable || failed;
        if (failed) continue;
        base_cursor input = {buf, buf + slot_bytes};
        struct fmt_root root;
        cn_status status = fmt_root_decode(input, size, &root, nullptr);
        if (status == CN_ERR_FORMAT_VERSION || status == CN_ERR_FORMAT_FEATURE) return status;
        if (status == CN_OK && found && memcmp(db_id, root.prologue.db_id, sizeof root.prologue.db_id) != 0)
            return CN_ERR_CORRUPT_ROOT;
        if (status == CN_OK) memcpy(db_id, root.prologue.db_id, sizeof root.prologue.db_id);
        found = found || status == CN_OK;
        marked = marked || fmt_creation_check(input);
        for (uint32_t i = 0; zero && i < slot_bytes; i++) zero = buf[i] == 0;
    }
    if (found) return CN_OK;
    if (unreadable) return CN_ERR_IO;
    // Only zeros of a file no longer than one slot, or the creation record, show that a creation was interrupted.
    *restart = marked || zero;
    return *restart ? CN_OK : CN_ERR_CORRUPT_ROOT;
}

cn_status ckpt_root_write(struct sch *sch, os_file *file, uint8_t slot, const struct fmt_root *root, uint8_t *buf,
                          uint32_t slot_bytes)
{
    // The slot's tail past the record is zero, because its decoder refuses any other byte.
    memset(buf, 0, slot_bytes);
    if (!fmt_root_encode(root, buf)) return CN_ERR_INTERNAL;
    CN_TRY(slot_write(sch, file, slot, buf, slot_bytes));
    return os_file_sync(file);
}

/* The file's size, the creation record in both slots and the first root, in memory: no root is written until the
 * default graph's checkpoint, so a crash before it leaves the creation record and no valid root. */
static cn_status create_layout(const struct ckpt_deps *deps, const struct ckpt_create_opts *opts, struct fmt_root *root,
                               struct base_error *err)
{
    uint64_t log_blocks = opts->log_bytes / FMT_PAGE_SIZE;
    if (opts->log_bytes < FMT_LOG_BYTES_MIN || opts->log_bytes > FMT_LOG_BYTES_MAX)
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "log_bytes outside 262,144 bytes to 1 GiB");
    uint32_t slot_bytes = 0;
    CN_TRY(ckpt_slot_bytes(deps->file, &slot_bytes));
    if (slot_bytes > FMT_PAGE_SIZE)
        return base_error_set(err, CN_ERR_SECTOR_SIZE, 0, "the device's sector is larger than a page");
    uint64_t file_pages = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE + log_blocks;
    // The space map needs pages past the log run: a limit at the run's end could only fail after growing the file.
    if (file_pages >= sm_max_pages(deps->max_file_bytes)) {
        char message[96];
        snprintf(message, sizeof message, "the log run reaches the size limit of %llu bytes",
                 (unsigned long long)deps->max_file_bytes);
        return base_error_set(err, CN_ERR_DISK_FULL, 0, message);
    }
    *root = (struct fmt_root){
        .prologue = {.magic = FMT_ROOT_MAGIC, .page_size = FMT_PAGE_SIZE},
        .generation = 1,
        .epoch = 1,
        .file_pages = file_pages,
        .log_epoch = 1,
        .log_start_page = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE,
        .log_blocks = (uint32_t)log_blocks,
        .sm_height = 1,
        .txn_id_bound = 1,
        .created_wall_ns = opts->wall_ns,
        .written_wall_ns = opts->wall_ns,
        .writer_version = "constellation 0.1",
    };
    memcpy(root->prologue.db_id, opts->db_id, sizeof root->prologue.db_id);
    // Zero pages of the run hold no block of any epoch. A file that keeps an older run is replaced only by api.
    if (deps->temp_shares_file) return tmp_database_resize(deps->temp, deps->file, file_pages * FMT_PAGE_SIZE);
    uint8_t *buf = sch_worker_scratch(deps->sch, SCH_SCRATCH_DECODE).ptr;
    memset(buf, 0, slot_bytes);
    fmt_creation_encode(opts->db_id, buf);
    // Slot A's record is durable before the file grows: a crash before then leaves at most one slot of zeros.
    CN_TRY(slot_write(deps->sch, deps->file, 0, buf, slot_bytes));
    CN_TRY(os_file_sync(deps->file));
    CN_TRY(slot_write(deps->sch, deps->file, 1, buf, slot_bytes));
    return os_file_resize(deps->file, file_pages * FMT_PAGE_SIZE);
}

cn_status ckpt_create(const struct ckpt_deps *deps, const struct ckpt_create_opts *opts, struct base_error *err)
{
    struct fmt_root root;
    struct ckpt *ckp = nullptr;
    cn_status status = create_layout(deps, opts, &root, err);
    if (status == CN_OK) status = ckpt_open_new(deps, &root, &ckp, err);
    if (status == CN_OK) status = ckpt_default_graph(ckp);
    ckpt_close(ckp);
    if (status != CN_OK && err != nullptr && err->code == CN_OK) base_error_set(err, status, 0, "creation failed");
    return status;
}

cn_status ckpt_slots_read(struct ckpt *ckp, bool read_write, struct ckpt_slots *out, struct base_error *err)
{
    *out = (struct ckpt_slots){0};
    uint64_t file_size = 0;
    CN_TRY(os_file_size(ckp->deps.file, &file_size));
    CN_TRY(ckpt_slot_bytes(ckp->deps.file, &ckp->slot_bytes));
    struct fmt_prologue prologue[2];
    bool prologue_ok[2] = {false, false};
    for (uint8_t slot = 0; slot < 2; slot++) {
        slot_load(ckp->deps.sch, ckp->deps.file, slot, file_size, ckp->buffers[slot], ckp->slot_bytes,
                  &out->unreadable[slot]);
        if (out->unreadable[slot]) continue;
        base_cursor input = {ckp->buffers[slot], ckp->buffers[slot] + ckp->slot_bytes};
        cn_status status = fmt_prologue_check(input, &prologue[slot]);
        // A newer format is refused from either prologue, before any body rule.
        if (status == CN_ERR_FORMAT_VERSION) return base_error_set(err, status, 0, "the file has a newer format");
        if (status == CN_ERR_FORMAT_FEATURE) return base_error_set(err, status, 0, "the file has another page size");
        prologue_ok[slot] = status == CN_OK;
        if (prologue_ok[slot] && prologue[slot].feature_ro_compat != 0 && read_write)
            return base_error_set(err, CN_ERR_FORMAT_FEATURE, 0, "the file needs a newer writer");
    }
    // Frames move one page at a time, which a larger sector cannot write whole (02-os.md rule 2).
    if (ckp->slot_bytes > FMT_PAGE_SIZE)
        return base_error_set(err, CN_ERR_SECTOR_SIZE, 0, "the device's sector is larger than the database's page");
    if (prologue_ok[0] && prologue_ok[1] && !fmt_prologues_agree(&prologue[0], &prologue[1]))
        return base_error_set(err, CN_ERR_CORRUPT_ROOT, 0, "the root slots name different databases");
    struct fmt_root *roots = ckp->slot_root;
    for (uint8_t slot = 0; slot < 2; slot++) {
        if (!prologue_ok[slot]) continue;
        base_cursor input = {ckp->buffers[slot], ckp->buffers[slot] + ckp->slot_bytes};
        out->valid[slot] = fmt_root_decode(input, file_size, &roots[slot], nullptr) == CN_OK;
    }
    if (!out->valid[0] && !out->valid[1]) {
        if (out->unreadable[0] || out->unreadable[1])
            return base_error_set(err, CN_ERR_IO, 0, "no root slot could be read and none is valid");
        return base_error_set(err, CN_ERR_CORRUPT_ROOT, 0, "no valid root slot");
    }
    if (out->valid[0] && out->valid[1] && roots[0].generation == roots[1].generation &&
        memcmp(ckp->buffers[0], ckp->buffers[1], ckp->slot_bytes) != 0)
        return base_error_set(err, CN_ERR_CORRUPT_ROOT, 0, "two root slots of one generation differ");
    out->chosen = out->valid[0] && (!out->valid[1] || roots[0].generation >= roots[1].generation) ? 0 : 1;
    out->root = roots[out->chosen];
    out->same = out->valid[0] && out->valid[1] && roots[0].generation == roots[1].generation;
    for (uint8_t slot = 0; slot < 2; slot++) ckp->slot_epoch[slot] = out->valid[slot] ? roots[slot].epoch : 0;
    return CN_OK;
}
