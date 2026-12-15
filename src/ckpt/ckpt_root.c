/* The two root slots: transfers, creation, and R1 to R4 of recovery. Only the checkpoint task and the open write a
 * slot, from group buffer 0. */
#include "ckpt_internal.h"

static const uint64_t slot_offset[2] = {FMT_SLOT_A_OFFSET, FMT_SLOT_B_OFFSET};

cn_status ckpt_read_id(struct sch *sch, os_file *file, uint8_t db_id[16], bool *empty)
{
    uint8_t *buf = sch_worker_scratch(sch, SCH_SCRATCH_DECODE).ptr;
    uint64_t size = 0;
    CN_TRY(os_file_size(file, &size));
    bool zero = size <= FMT_LOG_RUN_OFFSET + FMT_LOG_BYTES_MAX;
    *empty = false;
    for (uint32_t slot = 0; slot < 2; slot++) {
        if (size <= slot_offset[slot]) break;
        os_io req = {.file = file, .offset = slot_offset[slot], .buf = buf, .len = FMT_SLOT_SPAN, .op = OS_IO_READ};
        os_io *one = &req;
        CN_TRY(os_io_submit(&one, 1));
        sch_wait_io(sch, &req);
        if (req.status != CN_OK && req.status != CN_ERR_CORRUPT_TRUNCATED) return req.status;
        uint64_t available = size - req.offset;
        if (req.done_len != (available < req.len ? available : req.len)) return CN_ERR_IO;
        struct fmt_prologue prologue;
        if (req.done_len >= FMT_PROLOGUE_BYTES &&
            fmt_prologue_check((base_cursor){buf, buf + FMT_PROLOGUE_BYTES}, &prologue) == CN_OK) {
            memcpy(db_id, prologue.db_id, sizeof prologue.db_id);
            return CN_OK;
        }
        for (uint32_t i = 0; zero && i < req.done_len; i++) zero = buf[i] == 0;
    }
    *empty = zero;
    return zero ? CN_OK : CN_ERR_CORRUPT_ROOT;
}

cn_status ckpt_slot_bytes(os_file *file, uint32_t *out)
{
    uint32_t logical = 0, physical = 0;
    bool direct = false;
    CN_TRY(os_file_io_geometry(file, &logical, &physical, &direct));
    if (physical > FMT_SLOT_SPAN) return CN_ERR_UNSUPPORTED_DEVICE;
    *out = physical > FMT_ROOT_BYTES ? physical : FMT_ROOT_BYTES;
    return CN_OK;
}

cn_status ckpt_slot_io(struct sch *sch, os_file *file, uint8_t slot, uint8_t dir, uint8_t *buf, uint32_t slot_bytes)
{
    os_io req = {.file = file, .offset = slot_offset[slot], .buf = buf, .len = slot_bytes, .op = dir};
    os_io *one = &req;
    CN_TRY(os_io_submit(&one, 1));
    sch_wait_io(sch, &req);
    if (req.status == CN_OK && req.done_len != slot_bytes) return CN_ERR_IO;
    return req.status;
}

cn_status ckpt_root_write(struct sch *sch, os_file *file, uint8_t slot, const struct fmt_root *root, uint8_t *buf,
                          uint32_t slot_bytes)
{
    // The slot's tail past the record is zero: its decoder refuses any other byte.
    memset(buf, 0, slot_bytes);
    if (!fmt_root_encode(root, buf)) return CN_ERR_INTERNAL;
    CN_TRY(ckpt_slot_io(sch, file, slot, OS_IO_WRITE, buf, slot_bytes));
    return os_file_sync(file);
}

/* The file's size and its first root, in memory: no slot is written until the default graph's checkpoint, so a crash
 * before it leaves no valid prologue. */
static cn_status create_layout(const struct ckpt_deps *deps, const struct ckpt_create_opts *opts, struct fmt_root *root,
                               struct base_error *err)
{
    uint64_t log_blocks = opts->log_bytes / FMT_PAGE_SIZE;
    if (opts->log_bytes < FMT_LOG_BYTES_MIN || opts->log_bytes > FMT_LOG_BYTES_MAX)
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "ckpt: log size outside 262,144 bytes to 1 GiB");
    uint32_t slot_bytes = 0;
    CN_TRY(ckpt_slot_bytes(deps->file, &slot_bytes));
    if (slot_bytes > FMT_PAGE_SIZE)
        return base_error_set(err, CN_ERR_SECTOR_SIZE, 0, "ckpt: the device's sector is larger than a page");
    uint64_t file_pages = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE + log_blocks;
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
    // Zero pages of the run hold no block of any epoch; a file that keeps an older run is replaced only by api.
    if (deps->temp_shares_file) return tmp_database_resize(deps->temp, deps->file, file_pages * FMT_PAGE_SIZE);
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
    if (status != CN_OK && err != nullptr && err->code == CN_OK)
        base_error_set(err, status, 0, "ckpt: creation failed");
    return status;
}

/* R2: one slot read, tried twice; *unreadable when both fail. */
static cn_status slot_read(struct ckpt *ckp, uint8_t slot, uint64_t file_size, bool *unreadable)
{
    *unreadable = false;
    // A crash during create can leave the file shorter than a slot: that slot holds no root, its read did not fail.
    if (file_size < ckp->slot_bytes || slot_offset[slot] > file_size - ckp->slot_bytes) {
        memset(ckp->buffers[slot], 0, ckp->slot_bytes);
        return CN_OK;
    }
    for (uint32_t attempt = 0; attempt < 2; attempt++)
        if (ckpt_slot_io(ckp->deps.sch, ckp->deps.file, slot, OS_IO_READ, ckp->buffers[slot], ckp->slot_bytes) == CN_OK)
            return CN_OK;
    *unreadable = true;
    return CN_OK;
}

static cn_status refuse(struct base_error *err, cn_status code, const char *message)
{
    base_error_set(err, code, 0, message);
    return code;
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
        CN_TRY(slot_read(ckp, slot, file_size, &out->unreadable[slot]));
        if (out->unreadable[slot]) continue;
        base_cursor input = {ckp->buffers[slot], ckp->buffers[slot] + ckp->slot_bytes};
        cn_status status = fmt_prologue_check(input, &prologue[slot]);
        // A newer format is refused from either prologue, before any body rule.
        if (status == CN_ERR_FORMAT_VERSION) return refuse(err, status, "ckpt: the file has a newer format");
        if (status == CN_ERR_FORMAT_FEATURE) return refuse(err, status, "ckpt: the file has another page size");
        prologue_ok[slot] = status == CN_OK;
        if (prologue_ok[slot] && prologue[slot].feature_ro_compat != 0 && read_write)
            return refuse(err, CN_ERR_FORMAT_FEATURE, "ckpt: the file needs a newer writer");
    }
    // Frames move one page at a time, which a larger sector cannot write whole (02-os.md rule 2).
    if (ckp->slot_bytes > FMT_PAGE_SIZE)
        return refuse(err, CN_ERR_SECTOR_SIZE, "ckpt: the device's sector is larger than the database's page");
    if (prologue_ok[0] && prologue_ok[1] && !fmt_prologues_agree(&prologue[0], &prologue[1]))
        return refuse(err, CN_ERR_CORRUPT_ROOT, "ckpt: the root slots name different databases");
    struct fmt_root *roots = ckp->slot_root;
    for (uint8_t slot = 0; slot < 2; slot++) {
        if (!prologue_ok[slot]) continue;
        base_cursor input = {ckp->buffers[slot], ckp->buffers[slot] + ckp->slot_bytes};
        out->valid[slot] = fmt_root_decode(input, file_size, &roots[slot], nullptr) == CN_OK;
    }
    if (!out->valid[0] && !out->valid[1]) {
        if (out->unreadable[0] || out->unreadable[1])
            return refuse(err, CN_ERR_IO, "ckpt: no root slot could be read and none is valid");
        return refuse(err, CN_ERR_CORRUPT_ROOT, "ckpt: no valid root slot");
    }
    if (out->valid[0] && out->valid[1] && roots[0].generation == roots[1].generation &&
        memcmp(ckp->buffers[0], ckp->buffers[1], ckp->slot_bytes) != 0)
        return refuse(err, CN_ERR_CORRUPT_ROOT, "ckpt: two root slots of one generation differ");
    out->chosen = out->valid[0] && (!out->valid[1] || roots[0].generation >= roots[1].generation) ? 0 : 1;
    out->root = roots[out->chosen];
    out->same = out->valid[0] && out->valid[1] && roots[0].generation == roots[1].generation;
    for (uint8_t slot = 0; slot < 2; slot++) ckp->slot_epoch[slot] = out->valid[slot] ? roots[slot].epoch : 0;
    return CN_OK;
}
