/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef UPTOWN_JOURNAL_H
#define UPTOWN_JOURNAL_H

#include "uptown_platform.h"

#ifdef _WIN32
typedef HANDLE uptown_file_t;
#define UPTOWN_INVALID_FILE INVALID_HANDLE_VALUE
#define UPTOWN_JOURNAL_PATH_SIZE MAX_PATH

static inline int uptown_absolute_path(const char *path)
{
    return path[0] && path[1] == ':' && path[2] == '\\';
}

static inline uptown_file_t uptown_open_journal(const char *path, uint64_t *size)
{
    LARGE_INTEGER length;
    HANDLE fd = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (fd != INVALID_HANDLE_VALUE) {
        if (GetFileSizeEx(fd, &length)) {
            *size = (uint64_t)length.QuadPart;
            return fd;
        }
        CloseHandle(fd);
    }
    return INVALID_HANDLE_VALUE;
}

static inline int uptown_read_journal(uptown_file_t fd, void *data, size_t size)
{
    DWORD bytes;
    return ReadFile(fd, data, (DWORD)size, &bytes, NULL) && bytes == size;
}

static inline int uptown_write_journal(uptown_file_t fd, const void *data, size_t size)
{
    DWORD bytes;
    return WriteFile(fd, data, (DWORD)size, &bytes, NULL) && bytes == size;
}

static inline int uptown_truncate_journal(uptown_file_t fd, uint64_t size)
{
    (void)size;  /* Recovery truncates at the current file position. */
    return SetEndOfFile(fd) && FlushFileBuffers(fd);
}
#else
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>

typedef int uptown_file_t;
#define UPTOWN_INVALID_FILE (-1)
#define UPTOWN_JOURNAL_PATH_SIZE PATH_MAX

static inline int uptown_absolute_path(const char *path) { return path[0] == '/'; }

static inline uptown_file_t uptown_open_journal(const char *path, uint64_t *size)
{
    struct stat info;
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_DSYNC, 0600);
    if (fd >= 0) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
            *size = (uint64_t)info.st_size;
            return fd;
        }
        close(fd);
    }
    return UPTOWN_INVALID_FILE;
}

static inline int uptown_read_journal(uptown_file_t fd, void *data, size_t size)
{
    char *cursor = data;
    while (size) {
        ssize_t count = read(fd, cursor, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return 0;
        cursor += count;
        size -= (size_t)count;
    }
    return 1;
}

static inline int uptown_write_journal(uptown_file_t fd, const void *data, size_t size)
{
    const char *cursor = data;
    while (size) {
        ssize_t count = write(fd, cursor, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return 0;
        cursor += count;
        size -= (size_t)count;
    }
    return 1;
}

static inline int uptown_truncate_journal(uptown_file_t fd, uint64_t size)
{
    return ftruncate(fd, (off_t)size) == 0 && fsync(fd) == 0;
}
#endif
#endif
