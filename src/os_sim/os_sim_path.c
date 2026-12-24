/* The simulated namespace: volumes, directories, files and links, and the local walk over them. */
#include "os_drive.h"
#include "os_sim_internal.h"

cn_status os_temp_root(char *out, uint32_t cap)
{
    if (cap < 4) return CN_ERR_ARGUMENT;
    memcpy(out, "C:\\", 4);
    return CN_OK;
}

static bool os_sim_sep(char character)
{
    return character == '\\' || character == '/';
}

bool os_path_sep(char c)
{
    return os_sim_sep(c);
}

static char os_sim_fold(char character)
{
    return character >= 'A' && character <= 'Z' ? (char)(character + ('a' - 'A')) : character;
}

static uint32_t os_sim_volume_index(char letter)
{
    char folded = os_sim_fold(letter);
    return folded >= 'a' && folded <= 'z' ? (uint32_t)(folded - 'a') : OS_SIM_NONE;
}

static bool os_sim_is_root(uint32_t node)
{
    return os_sim.volumes[os_sim.nodes[node].volume].root == node && os_sim.nodes[node].kind == OS_SIM_DIR;
}

/* The upper case of one UTF-16 unit, as NTFS upcases name units: the simple mapping of a BMP code point to a BMP code
 * point; units of a supplementary code point stay as they are. */
static uint32_t os_sim_upcase(uint32_t code_point)
{
    uint32_t upper[3];
    if (code_point > 0xFFFF || base_ucd_upper(code_point, upper) != 1 || upper[0] > 0xFFFF) return code_point;
    return upper[0];
}

/* Names compare as NTFS compares them, by upcasing each UTF-16 unit, so "é" and "É" are one name. The upcase table
 * comes from the engine's Unicode data, not the volume's, so a volume formatted by another Windows build may fold a
 * few names differently. */
static bool os_sim_same_name(const char *left, size_t left_len, const char *right, size_t right_len)
{
    size_t at_left = 0, at_right = 0;
    while (at_left < left_len && at_right < right_len) {
        uint32_t left_point, right_point;
        size_t left_step = base_utf8_next((const uint8_t *)left + at_left, left_len - at_left, &left_point);
        size_t right_step = base_utf8_next((const uint8_t *)right + at_right, right_len - at_right, &right_point);
        if (left_step == 0 || right_step == 0 || os_sim_upcase(left_point) != os_sim_upcase(right_point)) return false;
        at_left += left_step;
        at_right += right_step;
    }
    return at_left == left_len && at_right == right_len && left_len != 0;
}

uint32_t os_sim_child(uint32_t dir, const char *name, size_t len)
{
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        const struct os_sim_node *node = &os_sim.nodes[i];
        if (node->kind == OS_SIM_FREE || node->parent != dir) continue;
        if (os_sim_same_name(node->name, strlen(node->name), name, len)) return i;
    }
    return OS_SIM_NONE;
}

/* The number of UTF-16 units in len bytes of valid UTF-8. */
static size_t os_sim_units(const char *text, size_t len)
{
    size_t units = 0;
    for (size_t at = 0; at < len;) {
        uint32_t code_point;
        size_t step = base_utf8_next((const uint8_t *)text + at, len - at, &code_point);
        CN_ASSERT(step != 0);
        units += code_point > 0xFFFF ? 2 : 1;
        at += step;
    }
    return units;
}

/* Whether a name component has a character that NtCreateFile refuses: a separator, the stream colon, a wildcard or a
 * control character. */
static bool os_sim_bad_chars(const char *name, size_t len)
{
    for (size_t i = 0; i < len; i++)
        if ((uint8_t)name[i] < 0x20 || strchr("\\/:*?\"<>|", name[i]) != nullptr) return true;
    return false;
}

/* Whether name is a DOS device name, which Win32 paths map to a device in any directory, case or extension. */
static bool os_sim_device_name(const char *name, size_t len)
{
    size_t base = 0;
    while (base < len && name[base] != '.') base++;
    while (base > 0 && name[base - 1] == ' ') base--;
    static const char *const devices[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++)
        if (os_sim_same_name(name, base, devices[i], strlen(devices[i]))) return true;
    // COM and LPT take a digit or a superscript one, two or three, whose UTF-8 is two bytes.
    bool port = base >= 4 && (os_sim_same_name(name, 3, "COM", 3) || os_sim_same_name(name, 3, "LPT", 3));
    if (port && base == 4) return name[3] >= '0' && name[3] <= '9';
    if (!port || base != 5) return false;
    return memcmp(name + 3, "\u00B9", 2) == 0 || memcmp(name + 3, "\u00B2", 2) == 0 ||
           memcmp(name + 3, "\u00B3", 2) == 0;
}

cn_status os_sim_name_check(const char *name, bool listed)
{
    size_t len = strnlen(name, OS_SIM_NAME);
    if (len == 0 || len == OS_SIM_NAME || os_sim_bad_chars(name, len)) return CN_ERR_ARGUMENT;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return CN_ERR_ARGUMENT;
    if (base_utf8_check((const uint8_t *)name, len) != len || os_sim_units(name, len) > OS_SIM_NAME_UNITS)
        return CN_ERR_ARGUMENT;
    bool unreachable = name[len - 1] == '.' || name[len - 1] == ' ' || os_sim_device_name(name, len);
    return listed || !unreachable ? CN_OK : CN_ERR_ARGUMENT;
}

cn_status os_sim_node_create(uint8_t kind, uint32_t parent, uint32_t volume, const char *name, uint32_t *out)
{
    *out = OS_SIM_NONE;
    // A new entry needs a file record, which a full disk does not have.
    if (parent != OS_SIM_NONE && os_sim.disk_used >= os_sim.disk_limit) return CN_ERR_DISK_FULL;
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        struct os_sim_node *node = &os_sim.nodes[i];
        if (node->kind != OS_SIM_FREE) continue;
        memset(node, 0, sizeof(*node));
        node->ident = ++os_sim.next_ident;
        node->kind = kind;
        node->volume = (uint8_t)volume;
        node->parent = parent;
        node->durable_parent = OS_SIM_NONE;
        node->blocks = node->pending_head = node->pending_tail = OS_SIM_NONE;
        memcpy(node->name, name, strnlen(name, OS_SIM_NAME - 1));
        *out = i;
        return CN_OK;
    }
    os_sim_trap("more than 1,024 names at once, a test-only bound");
}

void os_sim_node_free(uint32_t node)
{
    struct os_sim_node *entry = &os_sim.nodes[node];
    if (entry->kind == OS_SIM_FILE) {
        os_sim_store_truncate(node, 0);
        os_sim.disk_used -= entry->size;
    }
    entry->kind = OS_SIM_FREE;
}

static void os_sim_name_settle(struct os_sim_node *entry)
{
    entry->name_durable = true;
    entry->durable_parent = entry->parent;
    memcpy(entry->durable_name, entry->name, OS_SIM_NAME);
}

void os_sim_dir_flush(uint32_t dir)
{
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        struct os_sim_node *entry = &os_sim.nodes[i];
        if (entry->kind == OS_SIM_FREE) continue;
        if (entry->parent == dir) os_sim_name_settle(entry);
        if (!entry->removed || entry->durable_parent != dir) continue;
        // The removal is on disk. A file that is still open lives on without a name until its last handle goes.
        entry->removed = false;
        entry->durable_parent = OS_SIM_NONE;
        if (entry->handles + entry->requests == 0) os_sim_node_free(i);
    }
}

void os_sim_make_durable(uint32_t node)
{
    for (uint32_t ancestor = node; os_sim.nodes[ancestor].parent != OS_SIM_NONE;
         ancestor = os_sim.nodes[ancestor].parent)
        os_sim_dir_flush(os_sim.nodes[ancestor].parent);
}

void os_sim_node_remove(uint32_t node)
{
    struct os_sim_node *entry = &os_sim.nodes[node];
    entry->parent = OS_SIM_NONE;
    entry->name_durable = false;
    if (entry->durable_parent != OS_SIM_NONE)
        entry->removed = true;
    else if (entry->handles + entry->requests == 0)
        os_sim_node_free(node); // never on disk, so no crash can bring it back
}

void os_sim_identity(uint32_t node, os_file_id *out)
{
    uint64_t serial = 0x51A0000000000000 | os_sim.nodes[node].volume;
    *out = (os_file_id){0};
    memcpy(out->bytes, &serial, sizeof(serial));
    memcpy(out->bytes + sizeof(serial), &os_sim.nodes[node].ident, sizeof(uint64_t));
}

cn_status os_sim_canonical(uint32_t node, char *out, uint32_t cap)
{
    if (cap == 0) return CN_ERR_ARGUMENT;
    out[0] = 0;
    size_t total = 2;
    if (os_sim_is_root(node)) total = 3;
    for (uint32_t ancestor = node; !os_sim_is_root(ancestor); ancestor = os_sim.nodes[ancestor].parent) {
        if (os_sim.nodes[ancestor].parent == OS_SIM_NONE) return CN_ERR_IO; // removed while open
        total += 1 + strlen(os_sim.nodes[ancestor].name);
    }
    if (total + 1 > cap) return CN_ERR_ARGUMENT;
    out[total] = 0;
    size_t end = total;
    for (uint32_t ancestor = node; !os_sim_is_root(ancestor); ancestor = os_sim.nodes[ancestor].parent) {
        size_t len = strlen(os_sim.nodes[ancestor].name);
        end -= len;
        memcpy(out + end, os_sim.nodes[ancestor].name, len);
        out[--end] = '\\';
    }
    out[0] = (char)('A' + os_sim.nodes[node].volume);
    out[1] = ':';
    out[2] = '\\';
    return CN_OK;
}

/* Starts a walk of text at the root of the volume, after checking that the volume is present and local. A path without
 * a drive starts on C:. A path such as "C:x" starts in the current directory of the drive, which is the root here. */
static cn_status os_sim_anchor(const char *text, uint32_t *dir, size_t *start)
{
    if (os_sim_sep(text[0]) && os_sim_sep(text[1])) return CN_ERR_NOT_LOCAL; // UNC and device paths
    uint32_t volume = 'c' - 'a';
    uint32_t named = os_sim_volume_index(text[0]);
    *start = 0;
    if (named < OS_SIM_VOLUMES && text[1] == ':') {
        volume = named;
        *start = os_sim_sep(text[2]) ? 3 : 2;
    }
    struct os_sim_volume_state *state = &os_sim.volumes[volume];
    if (!state->present || state->config.remote ||
        (state->config.drive_type && !os_local_drive(state->config.drive_type)))
        return CN_ERR_NOT_LOCAL;
    state->walks++;
    *dir = state->root;
    return CN_OK;
}

static void os_sim_leaf(struct os_sim_found *found, const char *name, size_t len)
{
    memcpy(found->leaf, name, len);
    found->leaf[len] = 0;
}

/* Walks the components of text from dir. It either stops at the first link to follow, returned in *link with the bounds
 * of its component, or fills found. */
static cn_status os_sim_components(const char *text, size_t start, uint32_t dir, uint32_t *mode,
                                   struct os_sim_found *found, uint32_t *link, size_t *link_start, size_t *link_end)
{
    *link = OS_SIM_NONE;
    for (;;) {
        while (os_sim_sep(text[start])) start++;
        if (text[start] == 0) {
            found->parent = os_sim.nodes[dir].parent;
            found->node = dir;
            os_sim_leaf(found, os_sim.nodes[dir].name, strlen(os_sim.nodes[dir].name));
            return CN_OK;
        }
        size_t end = start;
        while (text[end] != 0 && !os_sim_sep(text[end])) end++;
        size_t after = end;
        while (os_sim_sep(text[after])) after++;
        bool last = text[after] == 0;
        size_t len = end - start;
        if (os_sim_units(text + start, len) > OS_SIM_NAME_UNITS || os_sim_bad_chars(text + start, len))
            return CN_ERR_ARGUMENT;
        uint32_t child = os_sim_child(dir, text + start, len);
        if (child == OS_SIM_NONE) {
            if (!last) return CN_ERR_NOT_FOUND;
            found->parent = dir;
            os_sim_leaf(found, text + start, len);
            return CN_OK;
        }
        if (last && (*mode & OS_SIM_WALK_CREATE) != 0) {
            found->parent = dir;
            found->node = child;
            os_sim_leaf(found, text + start, len);
            return CN_OK;
        }
        uint32_t swapped = OS_SIM_NONE;
        // Another program renames a link over the name, without flushing the directory. No rename replaces a name that
        // an engine handle holds, because no handle shares deletion.
        if (last && (*mode & OS_SIM_WALK_SWAP) != 0 && os_sim.nodes[child].kind != OS_SIM_LINK &&
            os_sim.nodes[child].handles == 0 &&
            os_sim_node_create(OS_SIM_LINK, dir, os_sim.nodes[dir].volume, os_sim.nodes[child].name, &swapped) ==
                CN_OK) {
            os_sim.nodes[swapped].target[0] = '\\';
            os_sim_node_remove(child);
            child = swapped;
            *mode &= ~OS_SIM_WALK_SWAP;
        }
        if (os_sim.nodes[child].kind == OS_SIM_LINK) {
            if (last && (*mode & OS_SIM_WALK_NO_FOLLOW) != 0) return CN_ERR_FILE_ACCESS_DENIED;
            *link = child;
            *link_start = start;
            *link_end = end;
            return CN_OK;
        }
        if (last) {
            found->parent = dir;
            found->node = child;
            os_sim_leaf(found, text + start, len);
            return CN_OK;
        }
        if (os_sim.nodes[child].kind != OS_SIM_DIR) return CN_ERR_NOT_FOUND;
        dir = child;
        start = end;
    }
}

/* Rewrites text after its anchor without looking at the disk, as GetFullPathNameW does before the real walk: resolves
 * "." and "..", so a ".." after a link leaves the link's own directory, and drops the trailing dots and spaces Win32
 * parsing drops. Returns true when the path then names the NUL device, which a last component "nul", also with one
 * colon after it, does on Windows 11; the other device names stay plain names in a full path there. */
static bool os_sim_lexical(char *text, size_t anchor)
{
    size_t out = anchor, read = anchor;
    bool device = false;
    for (;;) {
        while (os_sim_sep(text[read])) read++;
        if (text[read] == 0) break;
        size_t end = read;
        while (text[end] != 0 && !os_sim_sep(text[end])) end++;
        size_t len = end - read;
        bool last = text[end] == 0;
        if (len == 2 && text[read] == '.' && text[read + 1] == '.') {
            while (out > anchor && !os_sim_sep(text[out - 1])) out--;
            if (out > anchor) out--;
        } else if (len != 1 || text[read] != '.') {
            // A last component loses every trailing dot and space; any other loses one trailing dot. Windows keeps both
            // dots of an inner "x..", but either way it only names a missing directory, since no name ends in a dot.
            while (last && len > 0 && (text[read + len - 1] == '.' || text[read + len - 1] == ' ')) len--;
            if (!last && text[end - 1] == '.') len--;
            size_t base = len > 0 && text[read + len - 1] == ':' ? len - 1 : len;
            while (last && base > 0 && (text[read + base - 1] == '.' || text[read + base - 1] == ' ')) base--;
            device = last && base == 3 && os_sim_fold(text[read]) == 'n' && os_sim_fold(text[read + 1]) == 'u' &&
                     os_sim_fold(text[read + 2]) == 'l';
            if (len > 0 && out > anchor) text[out++] = text[read - 1];
            memmove(text + out, text + read, len);
            out += len;
        }
        read = end;
    }
    text[out] = 0;
    return device;
}

/* Writes into out the path text with the component [link_start, link_end) replaced by target. A relative target keeps
 * what came before the component. One rooted at a separator starts at the root of the link's own volume. */
static cn_status os_sim_substitute(const char *text, size_t anchor, size_t link_start, size_t link_end,
                                   const char *target, char *out)
{
    size_t target_len = strlen(target);
    size_t rest_len = strlen(text + link_end);
    bool drive = os_sim_volume_index(target[0]) != OS_SIM_NONE && target[1] == ':';
    size_t kept = drive ? 0 : link_start;
    if (os_sim_sep(target[0])) kept = anchor == 0 || os_sim_sep(target[1]) ? 0 : anchor - 1; // UNC stays absolute
    if (kept + target_len + rest_len + 1 > OS_SIM_PATH) return CN_ERR_ARGUMENT;
    memcpy(out, text, kept);
    memcpy(out + kept, target, target_len + 1);
    memcpy(out + kept + target_len, text + link_end, rest_len + 1);
    return CN_OK;
}

cn_status os_sim_walk(const char *utf8_path, uint32_t mode, struct os_sim_found *found)
{
    found->parent = OS_SIM_NONE;
    found->node = OS_SIM_NONE;
    found->leaf[0] = 0;
    utf8_path = os_drive_path(utf8_path);
    size_t len = strnlen(utf8_path, OS_SIM_PATH);
    if (len == 0 || len == OS_SIM_PATH || base_utf8_check((const uint8_t *)utf8_path, len) != len)
        return CN_ERR_ARGUMENT;
    memcpy(os_sim.scratch[0], utf8_path, len + 1);
    uint32_t current = 0;
    for (uint32_t links = 0; links <= OS_SIM_LINKS_MAX; links++) {
        char *text = os_sim.scratch[current];
        uint32_t dir = OS_SIM_NONE, link = OS_SIM_NONE;
        size_t start = 0, link_start = 0, link_end = 0;
        if (os_sim_units(text, strlen(text)) >= OS_SIM_PATH_UNITS) return CN_ERR_ARGUMENT;
        CN_TRY(os_sim_anchor(text, &dir, &start));
        if (os_sim_lexical(text, start)) return CN_ERR_NOT_LOCAL;
        // A colon after the anchor names a stream; the real walk refuses it before it opens anything.
        if (strchr(text + start, ':') != nullptr) return CN_ERR_ARGUMENT;
        CN_TRY(os_sim_components(text, start, dir, &mode, found, &link, &link_start, &link_end));
        if (link == OS_SIM_NONE) return CN_OK;
        CN_TRY(os_sim_substitute(text, start, link_start, link_end, os_sim.nodes[link].target,
                                 os_sim.scratch[current ^ 1]));
        current ^= 1;
    }
    return CN_ERR_ARGUMENT;
}

cn_status os_path_identity(const char *utf8_path, os_file_id *out)
{
    *out = (os_file_id){0};
    os_sim_step(OS_SIM_KIND_OTHER, 0, true);
    const struct os_sim_fault_slot *fault = os_sim_fault_take(OS_SIM_CALL_PROBE);
    CN_TRY(os_sim_fault_status(fault));
    struct os_sim_found found = {0};
    CN_TRY(os_sim_walk(utf8_path, 0, &found));
    if (found.node == OS_SIM_NONE) return CN_ERR_NOT_FOUND;
    os_sim_identity(found.node, out);
    const struct os_sim_node *probed = &os_sim.nodes[found.node];
    if (os_sim_fault_kind(fault) != OS_SIM_REPLACE || probed->kind != OS_SIM_FILE || probed->handles != 0) return CN_OK;
    // Another program replaces the file between this probe and the caller's open, without flushing the directory. It
    // cannot do so while an engine handle holds the file, because no handle shares deletion.
    uint32_t replacement = OS_SIM_NONE;
    CN_TRY(os_sim_node_create(OS_SIM_FILE, probed->parent, probed->volume, probed->name, &replacement));
    os_sim_node_remove(found.node);
    return CN_OK;
}

cn_status os_sim_volume_add(char letter, const struct os_sim_volume *config)
{
    os_sim_enter();
    uint32_t index = os_sim_volume_index(letter);
    if (index == OS_SIM_NONE) return CN_ERR_ARGUMENT;
    struct os_sim_volume_state *state = &os_sim.volumes[index];
    if (state->present) return CN_ERR_FILE_EXISTS;
    struct os_sim_volume chosen = *config;
    if (chosen.logical_sector == 0) chosen.logical_sector = OS_SIM_SECTOR;
    if (chosen.physical_sector == 0) chosen.physical_sector = OS_SIM_SECTOR;
    bool powers = (chosen.logical_sector & (chosen.logical_sector - 1)) == 0 &&
                  (chosen.physical_sector & (chosen.physical_sector - 1)) == 0;
    if (!powers || chosen.logical_sector < OS_SIM_SECTOR || chosen.physical_sector < chosen.logical_sector)
        return CN_ERR_ARGUMENT;
    uint32_t root = OS_SIM_NONE;
    CN_TRY(os_sim_node_create(OS_SIM_DIR, OS_SIM_NONE, index, "", &root));
    os_sim.nodes[root].name_durable = true;
    *state = (struct os_sim_volume_state){.config = chosen, .root = root, .present = true};
    return CN_OK;
}

uint64_t os_sim_volume_walks(char letter)
{
    os_sim_enter();
    uint32_t index = os_sim_volume_index(letter);
    CN_ASSERT(index != OS_SIM_NONE);
    return os_sim.volumes[index].walks;
}

cn_status os_sim_link(const char *utf8_path, const char *target)
{
    os_sim_enter();
    size_t len = strnlen(target, OS_SIM_NAME);
    if (len == 0 || len == OS_SIM_NAME) return CN_ERR_ARGUMENT;
    struct os_sim_found found = {0};
    CN_TRY(os_sim_walk(utf8_path, OS_SIM_WALK_CREATE, &found));
    if (found.node != OS_SIM_NONE) return CN_ERR_FILE_EXISTS;
    uint32_t link = OS_SIM_NONE;
    CN_TRY(os_sim_node_create(OS_SIM_LINK, found.parent, os_sim.nodes[found.parent].volume, found.leaf, &link));
    memcpy(os_sim.nodes[link].target, target, len);
    os_sim_name_settle(&os_sim.nodes[link]);
    // Like a symbolic link made with or without the directory flag, depending on what its target is when it is made.
    struct os_sim_found reached = {0};
    os_sim.nodes[link].to_file = os_sim_walk(utf8_path, 0, &reached) == CN_OK && reached.node != OS_SIM_NONE &&
                                 os_sim.nodes[reached.node].kind == OS_SIM_FILE;
    return CN_OK;
}

/* Whether a crash keeps a name of node that was never made durable. */
static bool os_sim_name_kept(const struct os_sim_node *node, uint32_t policy, uint64_t choice)
{
    if (policy == OS_SIM_CRASH_KEEP) return true;
    return policy == OS_SIM_CRASH_RANDOM && (os_sim_mix(choice ^ os_sim_mix(node->ident)) & 1) != 0;
}

/* The entry that stays in dir under name, skipping entries that die or move back at this crash. */
static uint32_t os_sim_holder(uint32_t dir, const char *name, const bool *reverting)
{
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        const struct os_sim_node *node = &os_sim.nodes[i];
        if (node->kind == OS_SIM_FREE || node->parent != dir || node->doomed || reverting[i]) continue;
        if (os_sim_same_name(node->name, strlen(node->name), name, strlen(name))) return i;
    }
    return OS_SIM_NONE;
}

void os_sim_crash_names(uint32_t policy, uint64_t choice)
{
    static bool reverting[OS_SIM_NODES];
    // First, the change of each entry itself: it is kept as it is now, goes back to its durable name, or is gone if it
    // never had one.
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        struct os_sim_node *node = &os_sim.nodes[i];
        node->doomed = false;
        reverting[i] = false;
        if (node->kind == OS_SIM_FREE || os_sim_is_root(i)) continue;
        if (node->name_durable || os_sim_name_kept(node, policy, choice)) {
            node->doomed = node->parent == OS_SIM_NONE; // a removal that reached the disk
            continue;
        }
        reverting[i] = node->durable_parent != OS_SIM_NONE;
        node->doomed = !reverting[i];
    }
    // Then the entries that go back: each returns to its old name, unless an entry that stays holds that name now.
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        if (!reverting[i]) continue;
        struct os_sim_node *node = &os_sim.nodes[i];
        if (os_sim_holder(node->durable_parent, node->durable_name, reverting) == OS_SIM_NONE) {
            node->parent = node->durable_parent;
            memcpy(node->name, node->durable_name, OS_SIM_NAME);
        }
        node->doomed = node->parent == OS_SIM_NONE;
    }
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        struct os_sim_node *node = &os_sim.nodes[i];
        if (node->kind == OS_SIM_FREE) continue;
        for (uint32_t at = node->parent; at != OS_SIM_NONE && !node->doomed; at = os_sim.nodes[at].parent)
            node->doomed = os_sim.nodes[at].doomed;
    }
    for (uint32_t i = 0; i < OS_SIM_NODES; i++) {
        struct os_sim_node *node = &os_sim.nodes[i];
        if (node->kind == OS_SIM_FREE) continue;
        node->handles = node->requests = node->readers = node->writers = node->deleters = node->deny_read =
            node->deny_write = 0;
        node->temp = false;
        node->removed = false;
        if (node->doomed)
            os_sim_node_free(i);
        else
            os_sim_name_settle(node);
    }
    for (uint32_t i = 0; i < OS_SIM_FILES_MAX; i++) os_sim.files[i].dead = true;
    for (uint32_t i = 0; i < OS_SIM_DIRS_MAX; i++) os_sim.dirs[i].dead = true;
}
