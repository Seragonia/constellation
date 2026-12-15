#ifndef CN_OS_DRIVE_H
#define CN_OS_DRIVE_H

static inline bool os_local_drive(UINT type)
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
