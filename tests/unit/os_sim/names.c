/* The simulated namespace: share-mode locks, directory-relative calls, temp files, pools and the local walk. */
#include "sim_test.h"

#include <string.h>

static bool same_identity(const os_file_id *left, const os_file_id *right)
{
    return memcmp(left->bytes, right->bytes, sizeof(left->bytes)) == 0;
}

CN_TEST(u_os_sim_files)
{
    os_sim_reset(1);
    os_file *file = nullptr, *other = nullptr;
    os_dir *root = nullptr, *db_dir = nullptr, *again = nullptr;
    CN_CHECK(os_file_open("C:\\db\\x.db", OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_dir(root, "db", &db_dir, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_dir(root, "DB", &again, nullptr) == CN_ERR_FILE_EXISTS);
    uint32_t exclusive = OS_READ | OS_WRITE | OS_LOCK_EXCLUSIVE;
    CN_CHECK(os_file_open("C:\\db\\x.db", exclusive | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_open("C:\\db\\x.db", exclusive | OS_CREATE_NEW, &other, nullptr) == CN_ERR_FILE_EXISTS);
    struct base_error error;
    CN_CHECK(os_file_open("c:/DB/./X.DB", OS_READ, &other, &error) == CN_ERR_LOCKED);
    CN_CHECK(error.code == CN_ERR_LOCKED && strstr(error.message, "X.DB") != nullptr);
    os_file_id by_path, by_handle;
    CN_CHECK(os_path_identity("C:\\db\\..\\db\\x.db", &by_path) == CN_OK);
    CN_CHECK(os_file_identity(file, &by_handle) == CN_OK && same_identity(&by_path, &by_handle));
    char canonical[64];
    CN_CHECK(os_file_canonical(file, canonical, sizeof(canonical)) == CN_OK && strcmp(canonical, "C:\\db\\x.db") == 0);
    CN_CHECK(os_file_canonical(file, canonical, 5) == CN_ERR_ARGUMENT);
    // Below a directory means below it component by component: "C:\\d" is no prefix of "C:\\db".
    bool under = false;
    CN_CHECK(os_file_under(file, "C:\\db", 5, &under) == CN_OK && under);
    CN_CHECK(os_file_under(file, "C:\\db\\", 6, &under) == CN_OK && under);
    CN_CHECK(os_file_under(file, "C:\\", 3, &under) == CN_OK && under);
    CN_CHECK(os_file_under(file, "C:\\d", 4, &under) == CN_OK && !under);
    CN_CHECK(os_file_under(file, "C:\\db\\x.db", 10, &under) == CN_OK && !under);
    CN_CHECK(os_file_under(file, "C:\\db\\x.dbextra", 5, &under) == CN_OK && under);
    CN_CHECK(os_file_under(file, "C:\\\xff", 4, &under) == CN_ERR_ARGUMENT && !under);
    os_file_close(file);

    // Shared opens admit each other and refuse a writer.
    CN_CHECK(os_file_open("C:\\db\\x.db", OS_READ | OS_LOCK_SHARED, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_open("C:\\db\\x.db", OS_READ | OS_LOCK_SHARED, &other, nullptr) == CN_OK);
    os_file *writer = nullptr;
    CN_CHECK(os_file_open("C:\\db\\x.db", OS_READ | OS_WRITE, &writer, nullptr) == CN_ERR_LOCKED);
    os_file_close(other);
    os_file_close(file);

    // A staged file is published without replacing anything, then listed and removed. Its handle has delete access,
    // which no other open shares, and only such a handle can publish.
    os_file *staged = nullptr;
    bool published = false;
    CN_CHECK(os_dir_create_file(db_dir, "stage", OS_WRITE, &staged, nullptr) == CN_OK);
    CN_CHECK(os_dir_open_file(db_dir, "stage", OS_READ, &other, nullptr) == CN_ERR_LOCKED);
    CN_CHECK(os_dir_create_file(db_dir, "plain", OS_WRITE, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_dir_open_file(db_dir, "plain", OS_WRITE, &file, nullptr) == CN_OK);
    CN_CHECK(os_dir_publish(db_dir, file, "plain2", &published) == CN_ERR_FILE_ACCESS_DENIED);
    os_file_close(file);
    CN_CHECK(os_dir_remove(db_dir, "plain") == CN_OK);
    CN_CHECK(os_dir_publish(db_dir, staged, "x.db", &published) == CN_ERR_FILE_EXISTS);
    CN_CHECK(os_dir_publish(db_dir, staged, "y.db", &published) == CN_OK);
    CN_CHECK(os_dir_entry_identity(db_dir, "stage", &by_path) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_dir_entry_identity(db_dir, "y.db", &by_path) == CN_OK);
    CN_CHECK(os_file_identity(staged, &by_handle) == CN_OK && same_identity(&by_path, &by_handle));
    char name[OS_DIR_NAME_BYTES];
    bool is_dir = true;
    CN_CHECK(os_dir_next(db_dir, true, name, 16, &is_dir) == CN_ERR_ARGUMENT);
    uint32_t listed = 0;
    for (cn_status status = os_dir_next(db_dir, true, name, sizeof(name), &is_dir); status == CN_OK;
         status = os_dir_next(db_dir, false, name, sizeof(name), &is_dir))
        listed += !is_dir && (strcmp(name, "x.db") == 0 || strcmp(name, "y.db") == 0) ? 1 : 100;
    CN_CHECK(listed == 2);
    CN_CHECK(os_dir_next(root, true, name, sizeof(name), &is_dir) == CN_OK && is_dir && strcmp(name, "db") == 0);
    CN_CHECK(os_dir_remove(db_dir, "y.db") == CN_ERR_LOCKED);
    os_file_close(staged);
    CN_CHECK(os_dir_remove(db_dir, "y.db") == CN_OK);
    CN_CHECK(os_dir_remove(db_dir, "y.db") == CN_ERR_NOT_FOUND);
    CN_CHECK(os_dir_remove(root, "db") == CN_ERR_LOCKED);
    CN_CHECK(os_dir_remove(db_dir, "a/b") == CN_ERR_ARGUMENT);

    // A temp file lives while open.
    CN_CHECK(os_file_open("C:\\db\\t.tmp", OS_READ | OS_WRITE | OS_TEMP, &file, nullptr) == CN_OK);
    CN_CHECK(os_dir_entry_identity(db_dir, "t.tmp", &by_path) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_dir_entry_identity(db_dir, "t.tmp", &by_path) == CN_ERR_NOT_FOUND);
    os_dir_close(db_dir);
    CN_CHECK(os_dir_remove(root, "db") == CN_ERR_BUSY);

    // NtCreateFile refuses wildcards, quotes, redirection characters and controls in a name; NTFS folds case over
    // Unicode, so "é" and "É" are one name.
    const char *refused[] = {"a?b", "a*b", "a\"b", "a<b", "a>b", "a|b", "a\tb"};
    for (uint32_t i = 0; i < 7; i++) {
        CN_CHECK(os_dir_create_file(root, refused[i], OS_WRITE, &file, nullptr) == CN_ERR_ARGUMENT);
        CN_CHECK(os_path_identity(refused[i], &by_path) == CN_ERR_ARGUMENT);
    }
    CN_CHECK(os_dir_create_file(root, "caf\xC3\xA9", OS_WRITE, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_dir_create_file(root, "CAF\xC3\x89", OS_WRITE, &file, nullptr) == CN_ERR_FILE_EXISTS);
    CN_CHECK(os_path_identity("C:\\CAF\xC3\x89", &by_path) == CN_OK);
    os_dir_close(root);
}

CN_TEST(u_os_sim_pools)
{
    os_sim_reset(2);
    os_file *files[65];
    CN_CHECK(os_file_open("C:\\pool", OS_READ | OS_CREATE_NEW, &files[0], nullptr) == CN_OK);
    for (uint32_t i = 1; i < 64; i++) CN_CHECK(os_file_open("C:\\pool", OS_READ, &files[i], nullptr) == CN_OK);
    CN_CHECK(os_file_open("C:\\pool", OS_READ, &files[64], nullptr) == CN_ERR_BUSY);
    // A full pool refuses before anything is created.
    os_file_id id;
    CN_CHECK(os_file_open("C:\\new", OS_READ | OS_CREATE_NEW, &files[64], nullptr) == CN_ERR_BUSY);
    CN_CHECK(os_path_identity("C:\\new", &id) == CN_ERR_NOT_FOUND);
    os_file_close(files[7]);
    CN_CHECK(os_file_open("C:\\pool", OS_READ, &files[7], nullptr) == CN_OK);
    for (uint32_t i = 0; i < 64; i++) os_file_close(files[i]);
    os_dir *dirs[9];
    for (uint32_t i = 0; i < 8; i++) CN_CHECK(os_dir_open("C:\\", &dirs[i], nullptr) == CN_OK);
    CN_CHECK(os_dir_open("C:\\", &dirs[8], nullptr) == CN_ERR_BUSY);
    CN_CHECK(os_dir_create_dir(dirs[0], "made", &dirs[8], nullptr) == CN_ERR_BUSY);
    CN_CHECK(os_path_identity("C:\\made", &id) == CN_ERR_NOT_FOUND);
    os_dir_close(dirs[3]);
    CN_CHECK(os_dir_open("C:\\", &dirs[3], nullptr) == CN_OK);
    for (uint32_t i = 0; i < 8; i++) os_dir_close(dirs[i]);
    CN_CHECK(os_thread_start(256, nullptr, nullptr, 262144) == CN_ERR_ARGUMENT);
}

CN_TEST(u_os_path_local_walk)
{
    os_sim_reset(3);
    CN_CHECK(os_sim_volume_add('R', &(struct os_sim_volume){.remote = true}) == CN_OK);
    CN_CHECK(os_sim_volume_add('D', &(struct os_sim_volume){0}) == CN_OK);
    os_dir *root = nullptr, *data = nullptr, *target = nullptr;
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_create_dir(root, "data", &data, nullptr) == CN_OK);
    os_dir_close(root);
    CN_CHECK(os_dir_open("D:\\", &root, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_dir(root, "target", &target, nullptr) == CN_OK);
    os_file *file = nullptr;
    CN_CHECK(os_dir_create_file(target, "db", OS_READ | OS_WRITE, &file, nullptr) == CN_OK);
    os_file_close(file);
    // A symbolic link, a junction, a mount point and an automount trigger, all leading off the machine.
    CN_CHECK(os_sim_link("C:\\data\\sym", "R:\\db") == CN_OK);
    CN_CHECK(os_sim_link("C:\\data\\junction", "R:\\") == CN_OK);
    CN_CHECK(os_sim_link("C:\\data\\mount", "R:\\volume") == CN_OK);
    CN_CHECK(os_sim_link("C:\\data\\autofs", "\\\\server\\share") == CN_OK);
    const char *remote[] = {"C:\\data\\sym",        "C:\\data\\junction\\db", "C:\\data\\mount\\db",
                            "C:\\data\\autofs\\db", "\\\\server\\share\\db",  "R:\\db"};
    for (uint32_t i = 0; i < 6; i++) {
        CN_CHECK(os_file_open(remote[i], OS_READ | OS_WRITE, &file, nullptr) == CN_ERR_NOT_LOCAL);
        // A create never goes over the link it would follow, so only a link on the way fails as not local.
        cn_status created = i == 0 ? CN_ERR_FILE_EXISTS : CN_ERR_NOT_LOCAL;
        CN_CHECK(os_file_open(remote[i], OS_READ | OS_WRITE | OS_CREATE_NEW, &file, nullptr) == created);
        CN_CHECK(os_dir_open(remote[i], &root, nullptr) == CN_ERR_NOT_LOCAL);
    }
    CN_CHECK(os_sim_volume_walks('R') == 0);
    // A drive letter with no volume is not a fixed local drive either.
    CN_CHECK(os_file_open("Q:\\db", OS_READ, &file, nullptr) == CN_ERR_NOT_LOCAL);
    CN_CHECK(os_dir_open("Q:\\", &root, nullptr) == CN_ERR_NOT_LOCAL);

    // The same kinds of link to a local volume open the target.
    os_file_id direct_id, linked_id;
    CN_CHECK(os_path_identity("D:\\target\\db", &direct_id) == CN_OK);
    CN_CHECK(os_sim_link("C:\\data\\local", "D:\\target") == CN_OK);
    CN_CHECK(os_sim_link("C:\\data\\rel", "local\\db") == CN_OK);
    CN_CHECK(os_file_open("C:\\data\\local\\db", OS_READ, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_identity(file, &linked_id) == CN_OK && same_identity(&direct_id, &linked_id));
    os_file_close(file);
    CN_CHECK(os_path_identity("C:\\data\\rel", &linked_id) == CN_OK && same_identity(&direct_id, &linked_id));
    CN_CHECK(os_file_open("C:\\data\\rel", OS_READ | OS_NO_FOLLOW, &file, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(os_dir_open_dir(data, "local", &root) == CN_ERR_FILE_ACCESS_DENIED);
    CN_CHECK(os_sim_link("C:\\data\\loop", "C:\\data\\loop") == CN_OK);
    CN_CHECK(os_path_identity("C:\\data\\loop", &linked_id) == CN_ERR_ARGUMENT);
    // ".." is resolved in the text before any link, as Windows does, and a target rooted at a separator stays on the
    // link's own volume.
    os_file_id here_id;
    CN_CHECK(os_dir_create_file(data, "here", OS_WRITE, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_path_identity("C:\\data\\here", &here_id) == CN_OK);
    CN_CHECK(os_path_identity("C:\\data\\local\\..\\here", &linked_id) == CN_OK && same_identity(&here_id, &linked_id));
    CN_CHECK(os_sim_link("D:\\rooted", "\\target\\db") == CN_OK);
    CN_CHECK(os_path_identity("D:\\rooted", &linked_id) == CN_OK && same_identity(&direct_id, &linked_id));
    // Removing a link leaves its target.
    CN_CHECK(os_dir_remove(data, "local") == CN_OK && os_path_identity("D:\\target\\db", &linked_id) == CN_OK);
    // Clearing a directory removes its links, never what they lead to, and empties subdirectories first; a held file
    // stops it.
    os_dir *inner = nullptr;
    CN_CHECK(os_dir_create_dir(data, "inner", &inner, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(inner, "f", OS_WRITE, &file, nullptr) == CN_OK);
    os_dir_close(inner);
    CN_CHECK(os_dir_clear(data) == CN_ERR_LOCKED);
    os_file_close(file);
    CN_CHECK(os_dir_clear(data) == CN_OK && os_path_identity("D:\\target\\db", &linked_id) == CN_OK);
    char name[OS_DIR_NAME_BYTES];
    bool is_dir = false;
    CN_CHECK(os_dir_next(data, true, name, sizeof(name), &is_dir) == CN_EOF);
    os_dir_close(target);
    os_dir_close(data);
}

CN_TEST(u_os_sim_win32_names)
{
    os_sim_reset(16);
    os_dir *root = nullptr, *made = nullptr;
    os_file *file = nullptr, *staged = nullptr;
    os_file_id id, other_id;
    bool published = true;
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK);
    // A new name must stay reachable by Win32 paths, which strip a trailing dot or space and map device names.
    const char *unreachable[] = {"x.", "x ", "CON", "con.txt", "NUL .x", "COM1", "LPT0.log", "COM\xC2\xB9", "CONIN$"};
    for (uint32_t i = 0; i < 9; i++) {
        CN_CHECK(os_dir_create_file(root, unreachable[i], OS_WRITE, &file, nullptr) == CN_ERR_ARGUMENT);
        CN_CHECK(os_dir_create_dir(root, unreachable[i], &made, nullptr) == CN_ERR_ARGUMENT);
        CN_CHECK(os_dir_entry_identity(root, unreachable[i], &id) == CN_ERR_NOT_FOUND);
        CN_CHECK(os_dir_remove(root, unreachable[i]) == CN_ERR_NOT_FOUND);
    }
    CN_CHECK(os_dir_create_file(root, "stage", OS_WRITE, &staged, nullptr) == CN_OK);
    CN_CHECK(os_dir_publish(root, staged, "PRN", &published) == CN_ERR_ARGUMENT && !published);
    CN_CHECK(os_dir_publish(root, staged, "y.", &published) == CN_ERR_ARGUMENT && !published);
    os_file_close(staged);
    const char *plain[] = {"COM10", "CONX", "x..y", ".x"};
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(os_dir_create_file(root, plain[i], OS_WRITE, &file, nullptr) == CN_OK);
        os_file_close(file);
    }

    // A full path loses the trailing dots and spaces of its last component and a single trailing dot of the others,
    // as GetFullPathNameW strips them; only NUL is still a device in any directory.
    CN_CHECK(os_file_open("C:\\y. . ", OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    CN_CHECK(os_file_identity(file, &id) == CN_OK && os_path_identity("C:\\y", &other_id) == CN_OK);
    CN_CHECK(memcmp(id.bytes, other_id.bytes, sizeof(id.bytes)) == 0);
    os_file_close(file);
    CN_CHECK(os_dir_create_dir(root, "a", &made, nullptr) == CN_OK);
    os_dir_close(made);
    CN_CHECK(os_file_open("C:\\a.\\b", OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_path_identity("C:\\a\\b", &id) == CN_OK && os_path_identity("C:\\a..\\b", &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_path_identity("C:\\a \\b", &id) == CN_ERR_NOT_FOUND);
    CN_CHECK(os_dir_open("C:\\a\\...", &made, nullptr) == CN_OK);
    os_dir_close(made);
    CN_CHECK(os_file_open("C:\\a\\nul. .", OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_ERR_NOT_LOCAL);
    CN_CHECK(os_file_open("C:\\a\\nul.txt", OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    // Other device names are plain names in a full path, and such a name, once there, is listed, probed and removed.
    CN_CHECK(os_file_open("C:\\CON", OS_WRITE | OS_CREATE_NEW, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_dir_open_file(root, "CON", OS_READ, &file, nullptr) == CN_ERR_ARGUMENT);
    CN_CHECK(os_dir_entry_identity(root, "con", &id) == CN_OK && os_dir_remove(root, "CON") == CN_OK);
    os_dir_close(root);
}

CN_TEST(u_os_sim_links)
{
    os_sim_reset(17);
    os_dir *root = nullptr, *data = nullptr, *opened = nullptr;
    os_file *file = nullptr;
    os_file_id id;
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_create_dir(root, "data", &data, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(data, "f", OS_WRITE, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_dir_create_dir(data, "d", &opened, nullptr) == CN_OK);
    os_dir_close(opened);
    CN_CHECK(os_sim_link("C:\\data\\to_file", "f") == CN_OK && os_sim_link("C:\\data\\to_dir", "d") == CN_OK);
    CN_CHECK(os_sim_link("C:\\data\\dangling", "missing") == CN_OK);
    CN_CHECK(os_sim_link("C:\\data\\dangling", "f") == CN_ERR_FILE_EXISTS);
    // No create goes over an existing name, a link included, whether it would be followed or not.
    uint32_t creates[] = {OS_WRITE | OS_CREATE_NEW, OS_READ | OS_WRITE | OS_TEMP,
                          OS_WRITE | OS_CREATE_NEW | OS_NO_FOLLOW};
    for (uint32_t i = 0; i < 3; i++)
        CN_CHECK(os_file_open("C:\\data\\dangling", creates[i], &file, nullptr) == CN_ERR_FILE_EXISTS);
    CN_CHECK(os_path_identity("C:\\data\\missing", &id) == CN_ERR_NOT_FOUND);
    // Opened as a directory, a link to a file is not a directory, and a link to a directory is refused as a link.
    CN_CHECK(os_dir_open_dir(data, "to_file", &opened) == CN_ERR_ARGUMENT);
    CN_CHECK(os_dir_open_dir(data, "to_dir", &opened) == CN_ERR_FILE_ACCESS_DENIED);

    // A link swapped in between the walk's probe and its open, here one to the volume root: refused without
    // following, else followed.
    char canonical[16];
    os_sim_fail_nth(OS_SIM_CALL_OPEN, os_sim_calls(OS_SIM_CALL_OPEN) + 1, OS_SIM_REPLACE, CN_OK, false);
    CN_CHECK(os_file_open("C:\\data\\f", OS_READ | OS_NO_FOLLOW, &file, nullptr) == CN_ERR_FILE_ACCESS_DENIED);
    os_sim_fail_nth(OS_SIM_CALL_OPEN, os_sim_calls(OS_SIM_CALL_OPEN) + 1, OS_SIM_REPLACE, CN_OK, false);
    CN_CHECK(os_dir_open("C:\\data\\d", &opened, nullptr) == CN_OK);
    CN_CHECK(os_dir_canonical(opened, canonical, sizeof(canonical)) == CN_OK && strcmp(canonical, "C:\\") == 0);
    os_dir_close(opened);
    CN_CHECK(os_dir_entry_identity(data, "d", &id) == CN_OK &&
             os_dir_open_dir(data, "d", &opened) == CN_ERR_FILE_ACCESS_DENIED);
    os_dir_close(data);

    // A link is durable as soon as it is made.
    CN_CHECK(os_sim_link("C:\\kept", "data") == CN_OK);
    os_sim_crash(OS_SIM_CRASH_LOSE, 0);
    os_dir_close(root);
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_entry_identity(root, "kept", &id) == CN_OK);
    os_dir_close(root);
}

CN_TEST(u_os_sim_clear)
{
    os_sim_reset(18);
    os_dir *root = nullptr, *top = nullptr, *parent = nullptr, *child = nullptr, *held = nullptr;
    os_file *file = nullptr;
    os_file_id id;
    char name[OS_DIR_NAME_BYTES];
    bool is_dir = false;
    CN_CHECK(os_dir_open("C:\\", &root, nullptr) == CN_OK && os_dir_create_dir(root, "top", &top, nullptr) == CN_OK);
    // Subdirectories are emptied 32 levels down; a directory below that refuses the clear, even an empty one.
    parent = top;
    for (uint32_t level = 1; level <= 33; level++) {
        CN_CHECK(os_dir_create_dir(parent, "n", &child, nullptr) == CN_OK);
        if (level < 33 && parent != top) os_dir_close(parent);
        if (level < 33) parent = child;
    }
    os_dir_close(child);
    os_dir_close(parent);
    CN_CHECK(os_dir_clear(top) == CN_ERR_ARGUMENT);
    char deepest[80] = "C:\\top";
    for (size_t level = 1; level <= 32; level++) memcpy(deepest + 4 + 2 * level, "\\n", 3);
    CN_CHECK(os_dir_open(deepest, &parent, nullptr) == CN_OK);
    CN_CHECK(os_dir_remove(parent, "n") == CN_OK);
    os_dir_close(parent);
    CN_CHECK(os_dir_clear(top) == CN_OK && os_dir_next(top, true, name, sizeof(name), &is_dir) == CN_EOF);

    // A held subdirectory refuses the open for removal, so what it holds stays.
    CN_CHECK(os_dir_create_dir(top, "held", &held, nullptr) == CN_OK);
    CN_CHECK(os_dir_create_file(held, "inner", OS_WRITE, &file, nullptr) == CN_OK);
    os_file_close(file);
    CN_CHECK(os_dir_clear(top) == CN_ERR_LOCKED && os_dir_entry_identity(held, "inner", &id) == CN_OK);
    os_dir_close(held);
    CN_CHECK(os_dir_clear(top) == CN_OK);
    os_dir_close(top);
    os_dir_close(root);
}

CN_TEST(u_os_removable_read)
{
    const UINT types[] = {DRIVE_REMOVABLE, DRIVE_CDROM, DRIVE_REMOTE};
    for (uint32_t i = 0; i < 3; i++) {
        os_sim_reset(14);
        CN_CHECK(os_sim_volume_add('E', &(struct os_sim_volume){.drive_type = types[i]}) == CN_OK);
        os_file *file = nullptr;
        const char *path = "E:\\db";
        cn_status status = os_file_open(path, OS_CREATE_NEW | OS_READ | OS_WRITE, &file, nullptr);
        if (types[i] == DRIVE_REMOTE) {
            CN_CHECK(status == CN_ERR_NOT_LOCAL);
            continue;
        }
        CN_CHECK(status == CN_OK);
        os_file_close(file);
        CN_CHECK(os_file_open(path, OS_READ, &file, nullptr) == CN_OK);
        os_file_close(file);
        CN_CHECK(os_file_open("\\\\?\\E:\\db", OS_READ | OS_REGULAR, &file, nullptr) == CN_OK);
        os_file_close(file);
    }
}
