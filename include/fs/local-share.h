#ifndef AEMU_LOCAL_SHARE_H
#define AEMU_LOCAL_SHARE_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

typedef struct LocalShare {
    int root;
    bool writable;
} LocalShare;

/* The path identifies the parent within the export; the fd pins its identity. */
typedef struct LocalShareEntry {
    int parent_fd;
    const char* parent_path;
    const char* name;
} LocalShareEntry;

typedef struct LocalShareAttrs {
    bool set_mode, set_size;
    mode_t mode;
    off_t size;
    struct timespec times[2];
} LocalShareAttrs;

bool local_share_open(LocalShare* share, const char* directory, bool writable);
void local_share_close(LocalShare* share);
/* Look up a relative path in the export and pin the result. */
int local_share_lookup(const LocalShare* share, const char* path, struct stat* st);
/* Walk one component from a pinned directory, updating path on success. */
int local_share_walk(const LocalShare* share, int fd, char path[PATH_MAX],
                     const char* name, struct stat* st);
int local_share_reopen(const LocalShare* share, int fd, int flags);
int local_share_create(const LocalShare* share, const LocalShareEntry* entry,
                       int flags, mode_t mode);
int local_share_mkdir(const LocalShare* share, const LocalShareEntry* entry,
                      mode_t mode, struct stat* st);
int local_share_unlink(const LocalShare* share, const LocalShareEntry* entry, bool directory);
/* Return 1 for a move, 0 when both names already refer to the same file. */
int local_share_rename(const LocalShare* share, const LocalShareEntry* from,
                       const LocalShareEntry* to);
ssize_t local_share_write(const LocalShare* share, int fd, const void* data,
                          size_t size, off_t offset);
int local_share_setattr(const LocalShare* share, int fd, int opened, const LocalShareAttrs* attrs);

#endif
