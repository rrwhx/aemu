#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "fs/local-share.h"

#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/syscall.h>

bool local_share_open(LocalShare* share, const char* directory, bool writable) {
    int root = open(directory, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (root < 0) {
        return false;
    }
    *share = (LocalShare){.root = root, .writable = writable};
    return true;
}

void local_share_close(LocalShare* share) {
    close(share->root);
}

static bool may_write(const LocalShare* share) {
    if (!share->writable) {
        errno = EROFS;
        return false;
    }
    return true;
}

static int open_beneath(int dir, const char* path, int flags, mode_t mode) {
    const struct open_how how = {
        .flags = flags | O_NOFOLLOW | O_CLOEXEC,
        .mode = mode,
        .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV,
    };
    return syscall(SYS_openat2, dir, *path ? path : ".", &how, sizeof(how));
}

static int close_result(int fd, int result) {
    int error = errno;
    close(fd);
    errno = error;
    return result;
}

static int lookup(int root, const char* path, struct stat* st) {
    int fd = open_beneath(root, path, O_PATH, 0);
    if (fd < 0) {
        return -1;
    }
    int error = 0;
    if (fstat(fd, st) < 0) {
        error = errno;
    } else if (!S_ISDIR(st->st_mode) && !S_ISREG(st->st_mode) && !S_ISLNK(st->st_mode)) {
        error = EACCES;
    }
    if (error) {
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

int local_share_lookup(const LocalShare* share, const char* path, struct stat* st) {
    return lookup(share->root, path, st);
}

static void fd_path(char path[64], int fd) {
    snprintf(path, 64, "/proc/self/fd/%d", fd);
}

static bool valid_open_flags(int flags) {
    return !(flags & ~(O_ACCMODE | O_EXCL | O_TRUNC | O_APPEND | O_SYNC | O_DIRECTORY)) &&
           (flags & O_ACCMODE) != O_ACCMODE &&
           ((flags & O_ACCMODE) != O_RDONLY || !(flags & O_TRUNC));
}

int local_share_reopen(const LocalShare* share, int fd, int flags) {
    int access = flags & O_ACCMODE;
    if ((access != O_RDONLY || (flags & (O_APPEND | O_TRUNC))) && !may_write(share)) {
        return -1;
    }
    if (!valid_open_flags(flags)) {
        errno = EINVAL;
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        return -1;
    }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        errno = S_ISLNK(st.st_mode) ? ELOOP : EACCES;
        return -1;
    }
    /* The proc link refers to the already pinned inode. */
    char path[64];
    fd_path(path, fd);
    return open(path, (flags & ~O_EXCL) | O_CLOEXEC | O_NONBLOCK);
}

static bool valid_name(const char* name) {
    return *name && strlen(name) <= NAME_MAX && !strchr(name, '/') &&
           strcmp(name, ".") && strcmp(name, "..");
}

static bool same_inode(const struct stat* first, const struct stat* second) {
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino;
}

static int checked_directory(const LocalShare* share, int pinned_fd, const char* path,
                             struct stat* st) {
    struct stat pinned, current;
    if (fstat(pinned_fd, &pinned) < 0) {
        return -1;
    }
    if (!S_ISDIR(pinned.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    int fd = open_beneath(share->root, path, O_PATH | O_DIRECTORY, 0);
    if (fd < 0) {
        return -1;
    }
    if (fstat(fd, &current) < 0) {
        return close_result(fd, -1);
    }
    if (!same_inode(&pinned, &current)) {
        errno = ESTALE;
        return close_result(fd, -1);
    }
    if (st) {
        *st = current;
    }
    return fd;
}

static int walk_up(const LocalShare* share, char path[PATH_MAX], struct stat* st) {
    char* slash = strrchr(path, '/');
    size_t len = slash ? slash - path : 0;
    const char* name = slash ? slash + 1 : path;
    char upper[PATH_MAX];
    memcpy(upper, path, len);
    upper[len] = 0;
    int parent = open_beneath(share->root, upper, O_PATH | O_DIRECTORY, 0);
    if (parent < 0) {
        return -1;
    }

    /* Confirm the parent still contains the directory we are walking from. */
    int child = open_beneath(parent, name, O_PATH | O_DIRECTORY, 0);
    if (child < 0) {
        return close_result(parent, -1);
    }
    struct stat actual;
    if (close_result(child, fstat(child, &actual)) < 0) {
        return close_result(parent, -1);
    }
    if (!same_inode(st, &actual)) {
        errno = ESTALE;
        return close_result(parent, -1);
    }
    if (fstat(parent, st) < 0) {
        return close_result(parent, -1);
    }
    path[len] = 0;
    return parent;
}

int local_share_walk(const LocalShare* share, int fd, char path[PATH_MAX],
                     const char* name, struct stat* st) {
    int dir = checked_directory(share, fd, path, st);
    if (dir < 0) {
        return -1;
    }
    if (!strcmp(name, ".")) {
        return dir;
    }
    if (!strcmp(name, "..")) {
        return *path ? close_result(dir, walk_up(share, path, st)) : dir;
    }
    if (!valid_name(name)) {
        errno = EINVAL;
        return close_result(dir, -1);
    }
    size_t len = strlen(path);
    size_t name_len = strlen(name);
    if (len + !!len + name_len >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return close_result(dir, -1);
    }
    int next = close_result(dir, lookup(dir, name, st));
    if (next >= 0) {
        if (len) {
            path[len++] = '/';
        }
        memcpy(path + len, name, name_len + 1);
    }
    return next;
}

static int mutation_parent(const LocalShare* share, const LocalShareEntry* entry) {
    if (!may_write(share)) {
        return -1;
    }
    if (!valid_name(entry->name) || !entry->parent_path) {
        errno = EINVAL;
        return -1;
    }
    return checked_directory(share, entry->parent_fd, entry->parent_path, NULL);
}

int local_share_create(const LocalShare* share, const LocalShareEntry* entry,
                       int flags, mode_t mode) {
    if (!valid_open_flags(flags) || (flags & O_DIRECTORY)) {
        errno = EINVAL;
        return -1;
    }
    int parent = mutation_parent(share, entry);
    if (parent < 0) {
        return -1;
    }
    int fd = open_beneath(parent, entry->name, flags | O_CREAT | O_EXCL | O_NONBLOCK,
                          mode & 0777);
    if (fd < 0 && errno == EEXIST && !(flags & O_EXCL)) {
        struct stat st;
        int pinned = lookup(parent, entry->name, &st);
        if (pinned >= 0) {
            if (S_ISREG(st.st_mode)) {
                fd = local_share_reopen(share, pinned, flags);
            } else {
                errno = S_ISLNK(st.st_mode) ? ELOOP : EISDIR;
            }
            close_result(pinned, fd);
        }
    }
    return close_result(parent, fd);
}

int local_share_mkdir(const LocalShare* share, const LocalShareEntry* entry,
                      mode_t mode, struct stat* st) {
    int parent = mutation_parent(share, entry);
    if (parent < 0) {
        return -1;
    }
    int ret = mkdirat(parent, entry->name, mode & 0777);
    if (!ret) {
        ret = fstatat(parent, entry->name, st, AT_SYMLINK_NOFOLLOW);
    }
    return close_result(parent, ret);
}

int local_share_unlink(const LocalShare* share, const LocalShareEntry* entry, bool directory) {
    int parent = mutation_parent(share, entry);
    if (parent < 0) {
        return -1;
    }
    return close_result(parent, unlinkat(parent, entry->name, directory ? AT_REMOVEDIR : 0));
}

int local_share_rename(const LocalShare* share, const LocalShareEntry* from,
                       const LocalShareEntry* to) {
    int src = mutation_parent(share, from);
    if (src < 0) {
        return -1;
    }
    int dst = mutation_parent(share, to);
    if (dst < 0) {
        return close_result(src, -1);
    }
    struct stat old_inode, new_inode;
    bool same = fstatat(src, from->name, &old_inode, AT_SYMLINK_NOFOLLOW) == 0 &&
                fstatat(dst, to->name, &new_inode, AT_SYMLINK_NOFOLLOW) == 0 &&
                same_inode(&old_inode, &new_inode);
    int ret = renameat(src, from->name, dst, to->name);
    return close_result(src, close_result(dst, ret < 0 ? -1 : !same));
}

ssize_t local_share_write(const LocalShare* share, int fd, const void* data,
                          size_t size, off_t offset) {
    return may_write(share) ? pwrite(fd, data, size, offset) : -1;
}

int local_share_setattr(const LocalShare* share, int fd, int opened, const LocalShareAttrs* attrs) {
    if (!may_write(share)) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        return -1;
    }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        errno = EOPNOTSUPP;
        return -1;
    }
    int truncate_fd = -1;
    if (attrs->set_size) {
        if (opened >= 0) {
            int flags = fcntl(opened, F_GETFL);
            if (flags < 0) {
                return -1;
            }
            if ((flags & O_ACCMODE) != O_RDONLY) {
                truncate_fd = opened;
            }
        }
        if (truncate_fd < 0) {
            truncate_fd = local_share_reopen(share, fd, O_WRONLY);
        }
        if (truncate_fd < 0) {
            return -1;
        }
    }
    char path[64];
    fd_path(path, fd);
    int result = attrs->set_mode ? chmod(path, attrs->mode & 0777) : 0;
    if (!result && (attrs->times[0].tv_nsec != UTIME_OMIT || attrs->times[1].tv_nsec != UTIME_OMIT)) {
        result = utimensat(AT_FDCWD, path, attrs->times, 0);
    }
    /* Leave the potentially irreversible size change until last. */
    if (!result && attrs->set_size) {
        result = ftruncate(truncate_fd, attrs->size);
    }
    if (truncate_fd >= 0 && truncate_fd != opened) {
        return close_result(truncate_fd, result);
    }
    return result;
}
