#ifndef CN_OS_DRIVE_H
#define CN_OS_DRIVE_H

#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
/* GetDriveType's values, which the simulated volumes take on every host. */
enum : uint32_t { DRIVE_REMOVABLE = 2, DRIVE_FIXED = 3, DRIVE_REMOTE = 4, DRIVE_CDROM = 5, DRIVE_RAMDISK = 6 };
#endif

static inline bool os_local_drive(uint32_t type)
{
    return type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_CDROM;
}

static inline const char *os_drive_path(const char *path)
{
    if (strncmp(path, "\\\\?\\", 4) != 0) return path;
    bool letter = (path[4] >= 'A' && path[4] <= 'Z') || (path[4] >= 'a' && path[4] <= 'z');
    return letter && path[5] == ':' && path[6] == '\\' ? path + 4 : path;
}

#endif
