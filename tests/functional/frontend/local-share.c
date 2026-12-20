#define _GNU_SOURCE
#include "fs/local-share.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void check_walk(const LocalShare* share) {
    assert(mkdirat(share->root, "directory", 0755) == 0);
    struct stat st;
    int directory = local_share_lookup(share, "directory", &st);
    assert(directory >= 0);
    int file = openat(directory, "file", O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    assert(file >= 0);
    close(file);

    char path[PATH_MAX] = "directory";
    file = local_share_walk(share, directory, path, "file", &st);
    assert(file >= 0 && S_ISREG(st.st_mode) && !strcmp(path, "directory/file"));
    close(file);

    strcpy(path, "directory");
    int root = local_share_walk(share, directory, path, "..", &st);
    struct stat expected;
    assert(root >= 0 && !*path && fstat(share->root, &expected) == 0);
    assert(st.st_dev == expected.st_dev && st.st_ino == expected.st_ino);
    int clamped = local_share_walk(share, root, path, "..", &st);
    assert(clamped >= 0 && !*path && st.st_dev == expected.st_dev && st.st_ino == expected.st_ino);
    close(clamped);
    close(root);

    assert(renameat(share->root, "directory", share->root, "moved") == 0);
    assert(mkdirat(share->root, "directory", 0755) == 0);
    strcpy(path, "directory");
    assert(local_share_walk(share, directory, path, "file", &st) < 0 && errno == ESTALE);
    const LocalShareEntry entry = {
        .parent_fd = directory,
        .parent_path = "directory",
        .name = "new-file",
    };
    assert(local_share_create(share, &entry, O_WRONLY, 0600) < 0 && errno == ESTALE);
    close(directory);
}

static void check_truncate(const LocalShare* share) {
    int opened = openat(share->root, "contents", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(opened >= 0 && write(opened, "contents", 8) == 8);
    struct stat st;
    int fd = local_share_lookup(share, "contents", &st);
    assert(fd >= 0 && fchmod(opened, 0400) == 0);

    LocalShareAttrs attrs = {
        .set_size = true,
        .size = 4,
        .times = {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_OMIT}},
    };
    assert(local_share_setattr(share, fd, opened, &attrs) == 0);
    assert(fstat(opened, &st) == 0 && st.st_size == 4);

    /* A failed metadata update must leave the existing contents intact. */
    attrs.size = 0;
    attrs.times[1].tv_nsec = 1000000000;
    assert(local_share_setattr(share, fd, opened, &attrs) < 0 && errno == EINVAL);
    assert(fstat(opened, &st) == 0 && st.st_size == 4);
    close(fd);
    close(opened);
}

int main(int argc, char** argv) {
    LocalShare share;
    assert(argc == 2 && local_share_open(&share, argv[1], true));
    check_walk(&share);
    check_truncate(&share);
    local_share_close(&share);
    return 0;
}
