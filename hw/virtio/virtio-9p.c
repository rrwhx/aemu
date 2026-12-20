#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "fs/local-share.h"
#include "hw/virtio/virtio-9p.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/virtio_ids.h>
#include <sys/statfs.h>

enum {
    P9_HDR_SIZE = 7,
    P9_MSIZE = 65536,
    P9_MAX_WALK = 16,
    P9_MAX_FIDS = 1024,
    P9_RLERROR = 7,
    P9_TSTATFS = 8,
    P9_TLOPEN = 12,
    P9_TLCREATE = 14,
    P9_TSYMLINK = 16,
    P9_TMKNOD = 18,
    P9_TRENAME = 20,
    P9_TREADLINK = 22,
    P9_TGETATTR = 24,
    P9_TSETATTR = 26,
    P9_TXATTRWALK = 30,
    P9_TXATTRCREATE = 32,
    P9_TREADDIR = 40,
    P9_TFSYNC = 50,
    P9_TLINK = 70,
    P9_TMKDIR = 72,
    P9_TRENAMEAT = 74,
    P9_TUNLINKAT = 76,
    P9_TVERSION = 100,
    P9_TATTACH = 104,
    P9_TFLUSH = 108,
    P9_TWALK = 110,
    P9_TREAD = 116,
    P9_TWRITE = 118,
    P9_TCLUNK = 120,
    P9_TREMOVE = 122,
    P9_QTDIR = 0x80,
    P9_QTSYMLINK = 0x02,
    P9_STATS_BASIC = 0x7ff,
    P9_OPEN_ACCESS = 3,
    P9_OPEN_EXCL = 00000200,
    P9_OPEN_TRUNC = 00001000,
    P9_OPEN_APPEND = 00002000,
    P9_OPEN_DSYNC = 00010000,
    P9_OPEN_DIRECTORY = 00200000,
    P9_OPEN_SYNC = 04000000,
    P9_ATTR_MODE = 1 << 0,
    P9_ATTR_SIZE = 1 << 3,
    P9_ATTR_ATIME = 1 << 4,
    P9_ATTR_MTIME = 1 << 5,
    P9_ATTR_CTIME = 1 << 6,
    P9_ATTR_ATIME_SET = 1 << 7,
    P9_ATTR_MTIME_SET = 1 << 8,
    P9_AT_REMOVEDIR = 0x200,
    P9_MOUNT_TAG = 0,
};

typedef struct P9Fid {
    struct P9Fid* next;
    uint32_t id;
    int fd, opened;
    char* path;
} P9Fid;

typedef struct Virtio9p {
    LocalShare share;
    uint32_t msize;
    unsigned num_fids;
    P9Fid* fids;
    uint8_t request[P9_MSIZE], reply[P9_MSIZE];
    uint8_t config[];
} Virtio9p;

typedef struct P9Cursor {
    uint8_t* ptr;
    size_t left;
    bool failed;
} P9Cursor;

typedef struct P9String {
    const uint8_t* data;
    unsigned size;
} P9String;

static uint8_t* take(P9Cursor* c, size_t size) {
    if (size > c->left || c->failed) {
        c->failed = true;
        return NULL;
    }
    uint8_t* p = c->ptr;
    c->ptr += size;
    c->left -= size;
    return p;
}

static uint64_t get(P9Cursor* c, unsigned width) {
    const uint8_t* p = take(c, width);
    return p ? ldn_le_p(p, width) : 0;
}

static void put(P9Cursor* c, unsigned width, uint64_t value) {
    uint8_t* p = take(c, width);
    if (p) {
        stn_le_p(p, width, value);
    }
}

static P9String get_string(P9Cursor* c) {
    unsigned size = get(c, 2);
    return (P9String){take(c, size), size};
}

static void put_string(P9Cursor* c, const char* data, unsigned size) {
    put(c, 2, size);
    uint8_t* p = take(c, size);
    if (p) {
        memcpy(p, data, size);
    }
}

static void put_qid(P9Cursor* c, uint8_t type, uint64_t ino) {
    put(c, 1, type);
    put(c, 4, 0);
    put(c, 8, ino);
}

static void put_stat_qid(P9Cursor* c, const struct stat* st) {
    put_qid(c, S_ISDIR(st->st_mode) ? P9_QTDIR : S_ISLNK(st->st_mode) ? P9_QTSYMLINK
                                                                      : 0,
            st->st_ino);
}

static P9Fid** fid_slot(Virtio9p* s, uint32_t id) {
    P9Fid** slot = &s->fids;
    while (*slot && (*slot)->id != id) {
        slot = &(*slot)->next;
    }
    return slot;
}

static void clunk(Virtio9p* s, P9Fid** slot) {
    P9Fid* fid = *slot;
    *slot = fid->next;
    s->num_fids--;
    if (fid->opened >= 0 && fid->opened != fid->fd) {
        close(fid->opened);
    }
    close(fid->fd);
    free(fid->path);
    free(fid);
}

static int install_fid(Virtio9p* s, uint32_t id, int fd, const char* path, bool replace) {
    P9Fid** slot = fid_slot(s, id);
    if ((*slot && !replace) || id == UINT32_MAX) {
        return -EINVAL;
    }
    if (!*slot && s->num_fids == P9_MAX_FIDS) {
        return -EMFILE;
    }
    P9Fid* fid = malloc(sizeof(*fid));
    if (!fid) {
        return -ENOMEM;
    }
    char* name = path ? strdup(path) : NULL;
    if (path && !name) {
        free(fid);
        return -ENOMEM;
    }
    if (*slot) {
        clunk(s, slot);
    }
    *fid = (P9Fid){.next = *slot, .id = id, .fd = fd, .opened = -1, .path = name};
    *slot = fid;
    s->num_fids++;
    return 0;
}

static void reset(void* opaque) {
    Virtio9p* s = opaque;
    while (s->fids) {
        clunk(s, &s->fids);
    }
    s->msize = P9_MSIZE;
}

static bool copy_component(char component[NAME_MAX + 1], P9String name) {
    if (!name.size || name.size > NAME_MAX || memchr(name.data, '/', name.size) ||
        memchr(name.data, 0, name.size)) {
        return false;
    }
    memcpy(component, name.data, name.size);
    component[name.size] = 0;
    return true;
}

static int walk(Virtio9p* s, const P9Fid* fid, P9Cursor* in, P9Cursor* out) {
    uint32_t id = get(in, 4);
    unsigned count = get(in, 2);
    if (count > P9_MAX_WALK || (count && fid->opened >= 0)) {
        return -EINVAL;
    }
    if (count && !fid->path) {
        return -ESTALE;
    }
    P9String names[P9_MAX_WALK];
    for (unsigned i = 0; i < count; i++) {
        names[i] = get_string(in);
    }
    if (in->failed || in->left) {
        return -EPROTO;
    }
    uint8_t* walked_count = take(out, 2);
    if (!walked_count) {
        return -EMSGSIZE;
    }
    char path[PATH_MAX] = "";
    if (fid->path) {
        strcpy(path, fid->path);
    }
    struct stat st;
    int fd = fcntl(fid->fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }
    unsigned walked = 0;
    int status = 0;
    while (walked < count) {
        char component[NAME_MAX + 1];
        if (!copy_component(component, names[walked])) {
            status = -EINVAL;
            break;
        }
        int next = local_share_walk(&s->share, fd, path, component, &st);
        if (next < 0) {
            status = -errno;
            break;
        }
        close(fd);
        fd = next;
        put_stat_qid(out, &st);
        walked++;
    }
    stw_le_p(walked_count, walked);
    if (walked == count && !out->failed) {
        status = install_fid(s, id, fd, fid->path ? path : NULL, id == fid->id);
        if (!status) {
            return 0;
        }
    } else if (walked) {
        status = 0;
    }
    close(fd);
    return status;
}

static int getattr(const P9Fid* fid, P9Cursor* out) {
    struct stat st;
    if (fstat(fid->fd, &st) < 0) {
        return -errno;
    }
    put(out, 8, P9_STATS_BASIC);
    put_stat_qid(out, &st);
    put(out, 4, st.st_mode);
    put(out, 4, st.st_uid);
    put(out, 4, st.st_gid);
    uint64_t fields[] = {
        st.st_nlink,
        st.st_rdev,
        st.st_size,
        st.st_blksize,
        st.st_blocks,
        st.st_atim.tv_sec,
        st.st_atim.tv_nsec,
        st.st_mtim.tv_sec,
        st.st_mtim.tv_nsec,
        st.st_ctim.tv_sec,
        st.st_ctim.tv_nsec,
        0,
        0,
        0,
        0,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(fields); i++) {
        put(out, 8, fields[i]);
    }
    return 0;
}

static int statfs_reply(const P9Fid* fid, P9Cursor* out) {
    struct statfs st;
    if (fstatfs(fid->fd, &st) < 0) {
        return -errno;
    }
    put(out, 4, st.f_type);
    put(out, 4, st.f_bsize);
    put(out, 8, st.f_blocks);
    put(out, 8, st.f_bfree);
    put(out, 8, st.f_bavail);
    put(out, 8, st.f_files);
    put(out, 8, st.f_ffree);
    put(out, 8, 0);
    put(out, 4, st.f_namelen);
    return 0;
}

static int read_file(const P9Fid* fid, uint64_t offset, unsigned size, P9Cursor* out) {
    if (offset > INT64_MAX || out->left < 4) {
        return -EINVAL;
    }
    size = MIN(size, out->left - 4);
    ssize_t len = pread(fid->opened, out->ptr + 4, size, offset);
    if (len < 0) {
        return -errno;
    }
    put(out, 4, len);
    take(out, len);
    return 0;
}

static int read_dir(const P9Fid* fid, uint64_t offset, unsigned size, P9Cursor* out) {
    if (offset > LONG_MAX || out->left < 4) {
        return -EINVAL;
    }
    int fd = fcntl(fid->opened, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }
    DIR* dir = fdopendir(fd);
    if (!dir) {
        int error = errno;
        close(fd);
        return -error;
    }
    seekdir(dir, offset);
    uint8_t* count = take(out, 4);
    uint8_t* start = out->ptr;
    P9Cursor entries = {.ptr = start, .left = MIN(size, out->left)};
    struct dirent* entry;
    errno = 0;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) {
            continue;
        }
        unsigned len = strlen(entry->d_name);
        if (24 + len > entries.left) {
            break;
        }
        uint8_t type = entry->d_type;
        put_qid(&entries, type == DT_DIR ? P9_QTDIR : type == DT_LNK ? P9_QTSYMLINK
                                                                     : 0,
                entry->d_ino);
        put(&entries, 8, entry->d_off);
        put(&entries, 1, type);
        put_string(&entries, entry->d_name, len);
    }
    int error = errno;
    closedir(dir);
    if (error) {
        return -error;
    }
    stl_le_p(count, entries.ptr - start);
    take(out, entries.ptr - start);
    return 0;
}

static int attach(Virtio9p* s, P9Cursor* in, P9Cursor* out) {
    uint32_t id = get(in, 4);
    uint32_t auth = get(in, 4);
    get_string(in); /* uname */
    P9String name = get_string(in);
    get(in, 4); /* numeric uname */
    if (in->failed || in->left) {
        return -EPROTO;
    }
    if (auth != UINT32_MAX || name.size) {
        return -ENOENT;
    }
    struct stat st;
    int fd = local_share_lookup(&s->share, "", &st);
    if (fd < 0) {
        return -errno;
    }
    put_stat_qid(out, &st);
    int status = out->failed ? -EMSGSIZE : install_fid(s, id, fd, "", false);
    if (status) {
        close(fd);
    }
    return status;
}

static int version(Virtio9p* s, P9Cursor* in, P9Cursor* out) {
    uint32_t size = get(in, 4);
    P9String ver = get_string(in);
    if (in->failed || in->left || size < 256) {
        return -EPROTO;
    }
    reset(s);
    s->msize = MIN(size, P9_MSIZE);
    const char* reply = "unknown";
    if (ver.size == sizeof("9P2000.L") - 1 && !memcmp(ver.data, "9P2000.L", ver.size)) {
        reply = "9P2000.L";
    }
    put(out, 4, s->msize);
    put_string(out, reply, strlen(reply));
    return 0;
}

static int host_open_flags(unsigned flags) {
    static const struct {
        unsigned protocol;
        int host;
    } mapping[] = {
        {P9_OPEN_EXCL, O_EXCL},
        {P9_OPEN_TRUNC, O_TRUNC},
        {P9_OPEN_APPEND, O_APPEND},
        {P9_OPEN_DSYNC, O_DSYNC},
        {P9_OPEN_SYNC, O_SYNC},
        {P9_OPEN_DIRECTORY, O_DIRECTORY},
    };
    int host = flags & P9_OPEN_ACCESS;
    for (unsigned i = 0; i < ARRAY_SIZE(mapping); i++) {
        if (flags & mapping[i].protocol) {
            host |= mapping[i].host;
        }
    }
    return host;
}

static int open_fid(const LocalShare* share, P9Fid* fid, P9Cursor* in, P9Cursor* out) {
    unsigned flags = get(in, 4);
    if (in->failed || in->left || fid->opened >= 0) {
        return -EINVAL;
    }
    struct stat st;
    if (fstat(fid->fd, &st) < 0) {
        return -errno;
    }
    put_stat_qid(out, &st);
    put(out, 4, 0); /* iounit */
    if (out->failed) {
        return -EMSGSIZE;
    }
    fid->opened = local_share_reopen(share, fid->fd, host_open_flags(flags));
    return fid->opened < 0 ? -errno : 0;
}

static bool get_component(P9Cursor* in, char name[NAME_MAX + 1]) {
    P9String v = get_string(in);
    return !in->failed && copy_component(name, v) && strcmp(name, ".") && strcmp(name, "..");
}

static LocalShareEntry entry_at(const P9Fid* dir, const char* name) {
    return (LocalShareEntry){.parent_fd = dir->fd, .parent_path = dir->path, .name = name};
}

static bool child_path(const LocalShareEntry* entry, char path[PATH_MAX]) {
    if (!entry->parent_path) {
        return false;
    }
    int size = snprintf(path, PATH_MAX, "%s%s%s", entry->parent_path,
                        *entry->parent_path ? "/" : "", entry->name);
    return size >= 0 && size < PATH_MAX;
}

static int create_file(const LocalShare* share, P9Fid* fid, P9Cursor* in, P9Cursor* out) {
    char name[NAME_MAX + 1], path[PATH_MAX];
    if (fid->opened >= 0 || !get_component(in, name)) {
        return -EINVAL;
    }
    int flags = host_open_flags(get(in, 4));
    unsigned mode = get(in, 4);
    get(in, 4); /* gid: the export uses host credentials. */
    if (in->failed || in->left || out->left < 17) {
        return -EPROTO;
    }
    LocalShareEntry entry = entry_at(fid, name);
    if (!child_path(&entry, path)) {
        return -ESTALE;
    }
    char* saved_path = strdup(path);
    if (!saved_path) {
        return -ENOMEM;
    }
    int fd = local_share_create(share, &entry, flags, mode);
    if (fd < 0) {
        int ret = -errno;
        free(saved_path);
        return ret;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int ret = -errno;
        close(fd);
        free(saved_path);
        return ret;
    }
    close(fid->fd);
    free(fid->path);
    fid->path = saved_path;
    fid->fd = fid->opened = fd;
    put_stat_qid(out, &st);
    put(out, 4, 0);
    return 0;
}

static int write_file(const LocalShare* share, const P9Fid* fid, P9Cursor* in, P9Cursor* out) {
    uint64_t offset = get(in, 8);
    unsigned count = get(in, 4);
    const uint8_t* data = take(in, count);
    if (in->failed || in->left || out->left < 4 || offset > INT64_MAX) {
        return -EPROTO;
    }
    ssize_t written = local_share_write(share, fid->opened, data, count, offset);
    if (written < 0) {
        return -errno;
    }
    put(out, 4, written);
    return 0;
}

static int setattr(const LocalShare* share, const P9Fid* fid, P9Cursor* in) {
    unsigned valid = get(in, 4);
    unsigned mode = get(in, 4);
    get(in, 4); /* uid */
    get(in, 4); /* gid */
    uint64_t size = get(in, 8);
    int64_t atime = get(in, 8);
    uint64_t ansec = get(in, 8);
    int64_t mtime = get(in, 8);
    uint64_t mnsec = get(in, 8);
    if (in->failed || in->left) {
        return -EPROTO;
    }
    unsigned supported = P9_ATTR_MODE | P9_ATTR_SIZE | P9_ATTR_ATIME | P9_ATTR_MTIME |
                         P9_ATTR_CTIME | P9_ATTR_ATIME_SET | P9_ATTR_MTIME_SET;
    if (valid & ~supported) {
        return -EOPNOTSUPP;
    }
    if (((valid & P9_ATTR_SIZE) && size > INT64_MAX) ||
        ((valid & P9_ATTR_ATIME_SET) && ansec >= 1000000000) ||
        ((valid & P9_ATTR_MTIME_SET) && mnsec >= 1000000000)) {
        return -EINVAL;
    }
    const LocalShareAttrs attrs = {
        .set_mode = valid & P9_ATTR_MODE,
        .mode = mode,
        .set_size = valid & P9_ATTR_SIZE,
        .size = size,
        .times = {
            {.tv_sec = atime, .tv_nsec = valid & P9_ATTR_ATIME_SET ? (long)ansec : valid & P9_ATTR_ATIME ? UTIME_NOW
                                                                                                         : UTIME_OMIT},
            {.tv_sec = mtime, .tv_nsec = valid & P9_ATTR_MTIME_SET ? (long)mnsec : valid & P9_ATTR_MTIME ? UTIME_NOW
                                                                                                         : UTIME_OMIT},
        },
    };
    return local_share_setattr(share, fid->fd, fid->opened, &attrs) < 0 ? -errno : 0;
}

static int mkdir_request(const LocalShare* share, const P9Fid* fid, P9Cursor* in, P9Cursor* out) {
    char name[NAME_MAX + 1];
    if (!get_component(in, name)) {
        return -EINVAL;
    }
    unsigned mode = get(in, 4);
    get(in, 4); /* gid */
    if (in->failed || in->left || out->left < 13) {
        return -EPROTO;
    }
    LocalShareEntry entry = entry_at(fid, name);
    struct stat st;
    if (local_share_mkdir(share, &entry, mode, &st) < 0) {
        return -errno;
    }
    put_stat_qid(out, &st);
    return 0;
}

static bool path_under(const char* path, const char* prefix) {
    size_t len = strlen(prefix);
    return path && !strncmp(path, prefix, len) && (!path[len] || path[len] == '/');
}

static int unlink_request(Virtio9p* s, const P9Fid* dir, P9Cursor* in) {
    char name[NAME_MAX + 1], path[PATH_MAX];
    if (!get_component(in, name)) {
        return -EINVAL;
    }
    unsigned flags = get(in, 4);
    if (in->failed || in->left || (flags & ~P9_AT_REMOVEDIR)) {
        return -EINVAL;
    }
    LocalShareEntry entry = entry_at(dir, name);
    if (!child_path(&entry, path)) {
        return -ESTALE;
    }
    if (local_share_unlink(&s->share, &entry, flags & P9_AT_REMOVEDIR) < 0) {
        return -errno;
    }
    for (P9Fid* fid = s->fids; fid; fid = fid->next) {
        if (path_under(fid->path, path)) {
            free(fid->path);
            fid->path = NULL;
        }
    }
    return 0;
}

static int rename_request(Virtio9p* s, const P9Fid* old_dir, P9Cursor* in) {
    char old_name[NAME_MAX + 1], new_name[NAME_MAX + 1];
    if (!get_component(in, old_name)) {
        return -EINVAL;
    }
    const P9Fid* new_dir = *fid_slot(s, get(in, 4));
    if (!get_component(in, new_name) || in->left) {
        return -EPROTO;
    }
    if (!new_dir) {
        return -EBADF;
    }
    LocalShareEntry from = entry_at(old_dir, old_name), to = entry_at(new_dir, new_name);
    char old_path[PATH_MAX], new_path[PATH_MAX];
    if (!child_path(&from, old_path) || !child_path(&to, new_path)) {
        return -ESTALE;
    }

    /* Stage path updates before mutating the filesystem. Replaced fids
     * keep their pinned file but lose the path that named it. */
    struct {
        P9Fid* fid;
        char* path;
    } updates[P9_MAX_FIDS];
    unsigned count = 0;
    size_t old_len = strlen(old_path), new_len = strlen(new_path);
    int status;
    for (P9Fid* fid = s->fids; fid; fid = fid->next) {
        char* replacement = NULL;
        if (path_under(fid->path, old_path)) {
            const char* tail = fid->path + old_len;
            size_t len = new_len + strlen(tail);
            if (len >= PATH_MAX) {
                status = -ENAMETOOLONG;
                goto out;
            }
            replacement = malloc(len + 1);
            if (!replacement) {
                status = -ENOMEM;
                goto out;
            }
            memcpy(replacement, new_path, new_len);
            strcpy(replacement + new_len, tail);
        } else if (!path_under(fid->path, new_path)) {
            continue;
        }
        updates[count].fid = fid;
        updates[count++].path = replacement;
    }
    status = local_share_rename(&s->share, &from, &to);
    if (status < 0) {
        status = -errno;
    } else if (status > 0) {
        for (unsigned i = 0; i < count; i++) {
            free(updates[i].fid->path);
            updates[i].fid->path = updates[i].path;
        }
        return 0;
    }
out:
    for (unsigned i = 0; i < count; i++) {
        free(updates[i].path);
    }
    return status;
}

static int handle_message(Virtio9p* s, unsigned type, P9Cursor* in, P9Cursor* out) {
    switch (type) {
    case P9_TVERSION:
        return version(s, in, out);
    case P9_TATTACH:
        return attach(s, in, out);
    case P9_TFLUSH:
        get(in, 2);
        return 0; /* Requests complete synchronously. */
    case P9_TSYMLINK:
    case P9_TMKNOD:
    case P9_TRENAME:
    case P9_TXATTRCREATE:
    case P9_TLINK:
    case P9_TREMOVE:
        return s->share.writable ? -EOPNOTSUPP : -EROFS;
    }
    uint32_t id = get(in, 4);
    P9Fid** slot = fid_slot(s, id);
    P9Fid* fid = *slot;
    if (in->failed || !fid) {
        return -EBADF;
    }
    switch (type) {
    case P9_TWALK:
        return walk(s, fid, in, out);
    case P9_TLOPEN:
        return open_fid(&s->share, fid, in, out);
    case P9_TLCREATE:
        return create_file(&s->share, fid, in, out);
    case P9_TWRITE:
        return write_file(&s->share, fid, in, out);
    case P9_TGETATTR:
        get(in, 8);
        return getattr(fid, out);
    case P9_TSETATTR:
        return setattr(&s->share, fid, in);
    case P9_TMKDIR:
        return mkdir_request(&s->share, fid, in, out);
    case P9_TUNLINKAT:
        return unlink_request(s, fid, in);
    case P9_TRENAMEAT:
        return rename_request(s, fid, in);
    case P9_TSTATFS:
        return statfs_reply(fid, out);
    case P9_TREAD:
    case P9_TREADDIR: {
        uint64_t offset = get(in, 8);
        unsigned size = get(in, 4);
        if (in->failed || in->left) {
            return -EPROTO;
        }
        return type == P9_TREAD ? read_file(fid, offset, size, out) : read_dir(fid, offset, size, out);
    }
    case P9_TREADLINK: {
        char target[PATH_MAX];
        ssize_t len = readlinkat(fid->fd, "", target, sizeof(target));
        if (len < 0) {
            return -errno;
        }
        put_string(out, target, len);
        return 0;
    }
    case P9_TCLUNK:
        if (!in->left) {
            clunk(s, slot);
        }
        return 0;
    case P9_TFSYNC: {
        bool data_only = get(in, 4);
        if (in->failed || in->left || fid->opened < 0) {
            return -EBADF;
        }
        if (!s->share.writable) {
            return 0;
        }
        int ret = data_only ? fdatasync(fid->opened) : fsync(fid->opened);
        return ret < 0 ? -errno : 0;
    }
    case P9_TXATTRWALK:
        return -EOPNOTSUPP;
    default:
        return -EOPNOTSUPP;
    }
}

static VirtioResult request(void* opaque, VirtioRequest* req, uint32_t* used) {
    Virtio9p* s = opaque;
    uint64_t in_size = virtio_iov_size(req->out, req->out_num);
    size_t capacity = MIN(virtio_iov_size(req->in, req->in_num), s->msize);
    if (in_size < P9_HDR_SIZE || capacity < P9_HDR_SIZE + 4) {
        return VIRTIO_INVALID;
    }
    virtio_iov_read(req->out, req->out_num, 0, s->request, P9_HDR_SIZE);
    uint32_t size = ldl_le_p(s->request);
    unsigned type = s->request[4];
    uint16_t tag = lduw_le_p(s->request + 5);
    if (size < P9_HDR_SIZE || size > in_size || size > s->msize) {
        return VIRTIO_INVALID;
    }
    virtio_iov_read(req->out, req->out_num, P9_HDR_SIZE, s->request + P9_HDR_SIZE,
                    size - P9_HDR_SIZE);
    P9Cursor in = {.ptr = s->request + P9_HDR_SIZE, .left = size - P9_HDR_SIZE};
    P9Cursor out = {.ptr = s->reply + P9_HDR_SIZE, .left = capacity - P9_HDR_SIZE};
    int status = handle_message(s, type, &in, &out);
    if (!status && (in.failed || in.left || out.failed)) {
        status = -EPROTO;
    }
    if (status < 0) {
        type = P9_RLERROR;
        stl_le_p(s->reply + P9_HDR_SIZE, -status);
        *used = P9_HDR_SIZE + 4;
    } else {
        type++;
        *used = out.ptr - s->reply;
    }
    stl_le_p(s->reply, *used);
    s->reply[4] = type;
    stw_le_p(s->reply + 5, tag);
    virtio_iov_write(req->in, req->in_num, 0, s->reply, *used);
    return VIRTIO_COMPLETE;
}

static void destroy(void* opaque) {
    Virtio9p* s = opaque;
    reset(s);
    local_share_close(&s->share);
    free(s);
}

bool virtio_9p_init(VirtioDevice* dev, const char* directory, const char* tag, bool writable) {
    static const VirtioDeviceOps ops = {
        .kind = DEVICE_VIRTIO_9P,
        .id = VIRTIO_ID_9P,
        .queues = 1,
        .queue_size = 128,
        .request = request,
        .reset = reset,
        .destroy = destroy,
    };
    size_t tag_size = strlen(tag);
    if (!tag_size || tag_size > UINT16_MAX) {
        errno = EINVAL;
        return false;
    }
    size_t config_size = sizeof(uint16_t) + tag_size;
    Virtio9p* s = calloc(1, sizeof(*s) + config_size);
    if (!s) {
        return false;
    }
    s->msize = P9_MSIZE;
    if (!local_share_open(&s->share, directory, writable)) {
        free(s);
        return false;
    }
    stw_le_p(s->config, tag_size);
    memcpy(s->config + sizeof(uint16_t), tag, tag_size);
    *dev = (VirtioDevice){
        .ops = &ops,
        .opaque = s,
        .features = UINT64_C(1) << P9_MOUNT_TAG,
        .config = s->config,
        .config_size = config_size,
    };
    return true;
}
