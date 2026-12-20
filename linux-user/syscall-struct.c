#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "uaccess.h"
#include "abi.h"

#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <unistd.h>

typedef struct __attribute__((packed)) GuestStat32 {
    uint64_t dev;
    uint32_t dev_pad, ino32, mode, nlink, uid, gid;
    uint64_t rdev;
    uint32_t rdev_pad;
    uint64_t size;
    uint32_t blksize;
    uint64_t blocks;
    uint32_t atime_sec, atime_nsec, mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
    uint64_t ino;
} GuestStat32;
_Static_assert(sizeof(GuestStat32) == 96 && offsetof(GuestStat32, ino) == 88,
               "Linux i386 stat64 layout");

typedef struct GuestStat {
    uint64_t dev, ino;
#ifdef TARGET_X86_64
    uint64_t nlink;
    uint32_t mode, uid, gid, pad;
    uint64_t rdev, size, blksize;
#else
    uint32_t mode, nlink, uid, gid;
    uint64_t rdev, pad, size;
    uint32_t blksize, pad2;
#endif
    uint64_t blocks, atime_sec, atime_nsec, mtime_sec, mtime_nsec;
    uint64_t ctime_sec, ctime_nsec;
#ifdef TARGET_X86_64
    uint64_t reserved[3];
#else
    uint64_t reserved;
#endif
} GuestStat;
#ifdef TARGET_X86_64
_Static_assert(sizeof(GuestStat) == 144 && offsetof(GuestStat, blocks) == 64,
               "Linux x86-64 stat layout");
#else
_Static_assert(sizeof(GuestStat) == 128 && offsetof(GuestStat, blocks) == 64,
               "Linux asm-generic stat layout");
#endif

static int write_guest_stat(CPUState* cpu, uint64_t addr, const struct stat* st, bool abi32) {
    if (abi32) {
        GuestStat32 guest = {
            .dev = htole64(st->st_dev),
            .ino = htole64(st->st_ino),
            .ino32 = htole32(st->st_ino),
            .rdev = htole64(st->st_rdev),
            .mode = htole32(st->st_mode),
            .nlink = htole32(st->st_nlink),
            .uid = htole32(st->st_uid),
            .gid = htole32(st->st_gid),
            .size = htole64(st->st_size),
            .blocks = htole64(st->st_blocks),
            .blksize = htole32(st->st_blksize),
            .atime_sec = htole32(st->st_atim.tv_sec),
            .atime_nsec = htole32(st->st_atim.tv_nsec),
            .mtime_sec = htole32(st->st_mtim.tv_sec),
            .mtime_nsec = htole32(st->st_mtim.tv_nsec),
            .ctime_sec = htole32(st->st_ctim.tv_sec),
            .ctime_nsec = htole32(st->st_ctim.tv_nsec),
        };
        return copy_to_user(cpu, addr, &guest, sizeof(guest)) ? 0 : -EFAULT;
    }
    GuestStat guest = {
        .dev = htole64(st->st_dev),
        .ino = htole64(st->st_ino),
#ifdef TARGET_X86_64
        .nlink = htole64(st->st_nlink),
        .blksize = htole64(st->st_blksize),
#else
        .nlink = htole32(st->st_nlink),
        .blksize = htole32(st->st_blksize),
#endif
        .mode = htole32(st->st_mode),
        .uid = htole32(st->st_uid),
        .gid = htole32(st->st_gid),
        .rdev = htole64(st->st_rdev),
        .size = htole64(st->st_size),
        .blocks = htole64(st->st_blocks),
        .atime_sec = htole64(st->st_atim.tv_sec),
        .atime_nsec = htole64(st->st_atim.tv_nsec),
        .mtime_sec = htole64(st->st_mtim.tv_sec),
        .mtime_nsec = htole64(st->st_mtim.tv_nsec),
        .ctime_sec = htole64(st->st_ctim.tv_sec),
        .ctime_nsec = htole64(st->st_ctim.tv_nsec),
    };
    return copy_to_user(cpu, addr, &guest, sizeof(guest)) ? 0 : -EFAULT;
}

int linux_user_fstat(CPUState* cpu, int fd, uint64_t addr, bool abi32) {
    struct stat st;
    if (fstat(fd, &st) < 0) {
        return -errno;
    }
    return write_guest_stat(cpu, addr, &st, abi32);
}

static int read_stat_path(CPUState* cpu, int fd, uint64_t name, int flags, char* path) {
    if (name) {
        LinuxPathOperation op = flags & AT_SYMLINK_NOFOLLOW ? LINUX_PATH_ENTRY : LINUX_PATH_LOOKUP;
        int status = copy_user_path(cpu, fd, name, path, op);
        if (status) {
            return status;
        }
    } else if (flags & AT_EMPTY_PATH) {
        path[0] = '\0';
    } else {
        return -EFAULT;
    }
    return 0;
}

int linux_user_fstatat(CPUState* cpu, int fd, uint64_t name, uint64_t addr, int flags, bool abi32) {
    char path[PATH_MAX];
    int status = read_stat_path(cpu, fd, name, flags, path);
    if (status) {
        return status;
    }
    struct stat st;
    if (fstatat(fd, path, &st, flags) < 0) {
        return -errno;
    }
    return write_guest_stat(cpu, addr, &st, abi32);
}

int linux_user_statx(CPUState* cpu, int fd, uint64_t name, int flags, unsigned mask, uint64_t addr) {
    char path[PATH_MAX];
    int status = read_stat_path(cpu, fd, name, flags, path);
    if (status) {
        return status;
    }

    /* Linux statx has a common fixed-width layout for the little-endian
     * host and guest ABIs. Keep the kernel's returned extension fields. */
    struct statx st = {0};
    _Static_assert(sizeof(st) == 256, "Linux statx layout");
    if (statx(fd, path, flags, mask, &st) < 0) {
        return -errno;
    }
    return copy_to_user(cpu, addr, &st, sizeof(st)) ? 0 : -EFAULT;
}

int linux_user_pipe2(CPUState* cpu, uint64_t addr, int flags) {
    int fd[2];
    if (pipe2(fd, linux_user_open_flags(flags, true)) < 0) {
        return -errno;
    }
    return linux_user_fd_pair(cpu, addr, fd);
}

int linux_user_fd_pair(CPUState* cpu, uint64_t addr, int fd[2]) {
    uint32_t guest[] = {htole32(fd[0]), htole32(fd[1])};
    if (!copy_to_user(cpu, addr, guest, sizeof(guest))) {
        close(fd[0]);
        close(fd[1]);
        return -EFAULT;
    }
    return 0;
}

static bool put_words(CPUState* cpu, uint64_t addr, const uint64_t* words,
                      unsigned count, bool abi32) {
    uint8_t bytes[18 * sizeof(uint64_t)];
    unsigned width = abi32 ? 4 : 8;
    assert(count <= sizeof(bytes) / sizeof(uint64_t));
    for (unsigned i = 0; i < count; i++) {
        stn_le_p(bytes + i * width, width, words[i]);
    }
    return copy_to_user(cpu, addr, bytes, count * width);
}

int64_t linux_user_times(CPUState* cpu, uint64_t addr, bool abi32) {
    struct tms tms;
    errno = 0;
    clock_t result = times(&tms);
    if (result == (clock_t)-1 && errno) {
        return -errno;
    }
    if (addr) {
        uint64_t guest[] = {
            tms.tms_utime,
            tms.tms_stime,
            tms.tms_cutime,
            tms.tms_cstime,
        };
        if (!put_words(cpu, addr, guest, ARRAY_SIZE(guest), abi32)) {
            return -EFAULT;
        }
    }
    return result;
}

int linux_user_getrusage(CPUState* cpu, int who, uint64_t addr, bool abi32) {
    struct rusage usage;
    if (getrusage(who, &usage) < 0) {
        return -errno;
    }
    uint64_t guest[] = {
        usage.ru_utime.tv_sec,
        usage.ru_utime.tv_usec,
        usage.ru_stime.tv_sec,
        usage.ru_stime.tv_usec,
        usage.ru_maxrss,
        usage.ru_ixrss,
        usage.ru_idrss,
        usage.ru_isrss,
        usage.ru_minflt,
        usage.ru_majflt,
        usage.ru_nswap,
        usage.ru_inblock,
        usage.ru_oublock,
        usage.ru_msgsnd,
        usage.ru_msgrcv,
        usage.ru_nsignals,
        usage.ru_nvcsw,
        usage.ru_nivcsw,
    };
    return put_words(cpu, addr, guest, ARRAY_SIZE(guest), abi32) ? 0 : -EFAULT;
}

int linux_user_sysinfo(CPUState* cpu, uint64_t addr, bool abi32) {
    struct sysinfo info;
    if (sysinfo(&info) < 0) {
        return -errno;
    }
    /* The 32-bit ABI reports large memory sizes in multiples of mem_unit. */
    while (abi32 && (info.totalram > UINT32_MAX || info.totalswap > UINT32_MAX) &&
           info.mem_unit && info.mem_unit <= UINT32_MAX / 2) {
        info.mem_unit *= 2;
        info.totalram >>= 1;
        info.freeram >>= 1;
        info.sharedram >>= 1;
        info.bufferram >>= 1;
        info.totalswap >>= 1;
        info.freeswap >>= 1;
        info.totalhigh >>= 1;
        info.freehigh >>= 1;
    }
    unsigned width = abi32 ? 4 : 8;
    const uint64_t leading[] = {
        info.uptime,
        info.loads[0],
        info.loads[1],
        info.loads[2],
        info.totalram,
        info.freeram,
        info.sharedram,
        info.bufferram,
        info.totalswap,
        info.freeswap,
    };
    uint8_t guest[112] = {0};
    for (unsigned i = 0; i < ARRAY_SIZE(leading); i++) {
        stn_le_p(guest + i * width, width, leading[i]);
    }
    /* The process count occupies a word with padding in both layouts. */
    stw_le_p(guest + 10 * width, info.procs);
    stn_le_p(guest + 11 * width, width, info.totalhigh);
    stn_le_p(guest + 12 * width, width, info.freehigh);
    stl_le_p(guest + 13 * width, info.mem_unit);
    return copy_to_user(cpu, addr, guest, abi32 ? 64 : sizeof(guest)) ? 0 : -EFAULT;
}

int64_t linux_user_getdents64(CPUState* cpu, int fd, uint64_t addr, unsigned size) {
    /* linux_dirent64 has the same layout on all supported little-endian
     * ABIs. Let the host stop at a complete entry within the writable prefix. */
    size_t capacity = MIN(size, 65536u);
    void* data = linux_user_io_buffer(cpu, addr, &capacity, true);
    if (capacity && !data) {
        return -EFAULT;
    }
    ssize_t count = getdents64(fd, data, capacity);
    return count < 0 ? -errno : count;
}

/* Validate the entire descriptor array, but only hand the host the accessible
 * data prefix. A short transfer can finish before an inaccessible element. */
static int import_iov(CPUState* cpu, struct iovec* iov, const uint8_t* guest,
                      int count, bool abi32, bool writing) {
    unsigned width = abi32 ? 4 : 8;
    size_t remaining = linux_user_io_limit(cpu);
    int used = 0;

    for (int i = 0; i < count; i++, guest += 2 * width) {
        uint64_t base = ldn_le_p(guest, width);
        uint64_t len = ldn_le_p(guest + width, width);
        if (len > (abi32 ? INT32_MAX : INT64_MAX)) {
            return -EINVAL;
        }
        if (!len || !remaining) {
            continue;
        }
        size_t size = MIN(len, remaining);
        void* host = linux_user_io_buffer(cpu, base, &size, !writing);
        if (!host) {
            if (!used) {
                return -EFAULT;
            }
            remaining = 0;
            continue;
        }
        iov[used++] = (struct iovec){.iov_base = host, .iov_len = size};
        remaining = size < len ? 0 : remaining - size;
    }
    return used;
}

int linux_user_import_iov(CPUState* cpu, struct iovec** out, uint64_t addr,
                          uint64_t count, bool abi32, bool writing) {
    *out = NULL;
    if (!count || count > IOV_MAX) {
        return count ? -EINVAL : 0;
    }
    size_t bytes = count * (abi32 ? 8 : 16);
    struct iovec* iov = malloc(count * sizeof(*iov) + bytes);
    if (!iov) {
        return -ENOMEM;
    }
    uint8_t* guest = (uint8_t*)(iov + count);
    int n = copy_from_user(cpu, guest, addr, bytes) ? import_iov(cpu, iov, guest, count, abi32, writing) : -EFAULT;
    if (n < 0) {
        free(iov);
        return n;
    }
    *out = iov;
    return n;
}

int64_t linux_user_iov(CPUState* cpu, int fd, uint64_t addr, int count, bool abi32,
                       bool writing, bool positioned, int64_t offset) {
    struct iovec* iov;
    count = linux_user_import_iov(cpu, &iov, addr, count, abi32, writing);
    if (count < 0) {
        return count;
    }
    int64_t result;
    if (positioned) {
        result = writing ? pwritev(fd, iov, count, offset) : preadv(fd, iov, count, offset);
    } else {
        result = writing ? writev(fd, iov, count) : readv(fd, iov, count);
    }
    if (result < 0) {
        result = -errno;
    }
    free(iov);
    return result;
}

static int fcntl_lock(CPUState* cpu, int fd, int cmd, uint64_t addr, bool abi32, bool wide) {
    /* type and whence precede the offsets. i386 aligns even flock64 to
     * four bytes, while the LP64 layout aligns the offsets to eight. */
    const unsigned start = abi32 ? 4 : 8;
    const unsigned width = wide ? 8 : start;
    const unsigned length = start + width;
    const unsigned pid = length + width;
    const unsigned size = ROUND_UP(pid + sizeof(uint32_t), start);
    uint8_t guest[32];
    if (!copy_from_user(cpu, guest, addr, size)) {
        return -EFAULT;
    }
    int64_t offset = ldn_le_p(guest + start, width);
    int64_t count = ldn_le_p(guest + length, width);
    struct flock lock = {
        .l_type = lduw_le_p(guest),
        .l_whence = lduw_le_p(guest + 2),
        .l_start = width == 4 ? (int32_t)offset : offset,
        .l_len = width == 4 ? (int32_t)count : count,
        .l_pid = ldl_le_p(guest + pid),
    };
    if (fcntl(fd, cmd, &lock) < 0) {
        return -errno;
    }
    if (cmd == F_GETLK || cmd == F_OFD_GETLK) {
        if (width == 4 &&
            ((int32_t)lock.l_start != lock.l_start || (int32_t)lock.l_len != lock.l_len)) {
            return -EOVERFLOW;
        }
        stw_le_p(guest, lock.l_type);
        stw_le_p(guest + 2, lock.l_whence);
        stn_le_p(guest + start, width, lock.l_start);
        stn_le_p(guest + length, width, lock.l_len);
        stl_le_p(guest + pid, lock.l_pid);
        return copy_to_user(cpu, addr, guest, size) ? 0 : -EFAULT;
    }
    return 0;
}

static int fcntl_owner(CPUState* cpu, int fd, int cmd, uint64_t addr) {
    uint32_t guest[2];
    struct f_owner_ex owner;
    if (cmd == F_SETOWN_EX) {
        if (!copy_from_user(cpu, guest, addr, sizeof(guest))) {
            return -EFAULT;
        }
        owner.type = le32toh(guest[0]);
        owner.pid = le32toh(guest[1]);
    }

    if (fcntl(fd, cmd, &owner) < 0) {
        return -errno;
    }
    if (cmd == F_GETOWN_EX) {
        guest[0] = htole32(owner.type);
        guest[1] = htole32(owner.pid);
        if (!copy_to_user(cpu, addr, guest, sizeof(guest))) {
            return -EFAULT;
        }
    }
    return 0;
}

#ifdef F_GET_RW_HINT
static int fcntl_rw_hint(CPUState* cpu, int fd, int cmd, uint64_t addr) {
    bool input = cmd == F_SET_RW_HINT || cmd == F_SET_FILE_RW_HINT;
    uint64_t guest;
    uint64_t value = 0;
    if (input) {
        if (!copy_from_user(cpu, &guest, addr, sizeof(guest))) {
            return -EFAULT;
        }
        value = le64toh(guest);
    }
    if (fcntl(fd, cmd, &value) < 0) {
        return -errno;
    }
    if (!input) {
        guest = htole64(value);
        if (!copy_to_user(cpu, addr, &guest, sizeof(guest))) {
            return -EFAULT;
        }
    }
    return 0;
}
#endif

int linux_user_fcntl(CPUState* cpu, int fd, int cmd, uint64_t arg, bool abi32, bool wide) {
    if (abi32) {
        switch (cmd) {
        case 12:
            return wide ? fcntl_lock(cpu, fd, F_GETLK, arg, true, true) : -EINVAL;
        case 13:
            return wide ? fcntl_lock(cpu, fd, F_SETLK, arg, true, true) : -EINVAL;
        case 14:
            return wide ? fcntl_lock(cpu, fd, F_SETLKW, arg, true, true) : -EINVAL;
        case F_OFD_GETLK:
        case F_OFD_SETLK:
        case F_OFD_SETLKW:
            return wide ? fcntl_lock(cpu, fd, cmd, arg, true, true) : -EINVAL;
        }
    }
    switch (cmd) {
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
        return fcntl_lock(cpu, fd, cmd, arg, abi32, false);
    case F_GETOWN_EX:
    case F_SETOWN_EX:
        return fcntl_owner(cpu, fd, cmd, arg);
#ifdef F_GET_RW_HINT
    case F_GET_RW_HINT:
    case F_SET_RW_HINT:
    case F_GET_FILE_RW_HINT:
    case F_SET_FILE_RW_HINT:
        return fcntl_rw_hint(cpu, fd, cmd, arg);
#endif
    case F_GETFL: {
        int flags = fcntl(fd, F_GETFL);
        return flags < 0 ? -errno : (int)linux_user_open_flags(flags, false);
    }
    case F_SETFL:
        return fcntl(fd, F_SETFL, linux_user_open_flags(arg, true)) < 0 ? -errno : 0;
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_GETFD:
    case F_SETFD:
    case F_GETOWN:
    case F_SETOWN:
    case F_GETSIG:
    case F_SETSIG:
    case F_GETLEASE:
    case F_SETLEASE:
    case F_NOTIFY:
    case F_GETPIPE_SZ:
    case F_SETPIPE_SZ:
    case F_GET_SEALS:
    case F_ADD_SEALS: {
        errno = 0;
        int result = fcntl(fd, cmd, (int)arg);
        return result == -1 && errno ? -errno : result;
    }
    default:
        return -EINVAL;
    }
}

/* These Linux terminal records use a fixed layout on the supported guests. */
typedef struct GuestTermios {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
} GuestTermios;
typedef struct GuestTermios2 {
    GuestTermios termios;
    uint32_t ispeed, ospeed;
} GuestTermios2;
typedef struct GuestTermio {
    uint16_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[8], pad;
} GuestTermio;
_Static_assert(sizeof(GuestTermios) == 36 && sizeof(GuestTermios2) == 44 &&
                   sizeof(GuestTermio) == 18 && sizeof(struct winsize) == 8,
               "Linux terminal ioctl layouts");

enum { IOCTL_IN = 1,
       IOCTL_OUT = 2 };

int linux_user_ioctl(CPUState* cpu, int fd, unsigned cmd, uint64_t arg) {
    static const struct {
        unsigned cmd, size, direction;
    } layouts[] = {
        {TCGETS, sizeof(GuestTermios), IOCTL_OUT},
        {TCSETS, sizeof(GuestTermios), IOCTL_IN},
        {TCSETSW, sizeof(GuestTermios), IOCTL_IN},
        {TCSETSF, sizeof(GuestTermios), IOCTL_IN},
        {TCGETA, sizeof(GuestTermio), IOCTL_OUT},
        {TCSETA, sizeof(GuestTermio), IOCTL_IN},
        {TCSETAW, sizeof(GuestTermio), IOCTL_IN},
        {TCSETAF, sizeof(GuestTermio), IOCTL_IN},
        {_IOR('T', 0x2a, GuestTermios2), sizeof(GuestTermios2), IOCTL_OUT},
        {_IOW('T', 0x2b, GuestTermios2), sizeof(GuestTermios2), IOCTL_IN},
        {_IOW('T', 0x2c, GuestTermios2), sizeof(GuestTermios2), IOCTL_IN},
        {_IOW('T', 0x2d, GuestTermios2), sizeof(GuestTermios2), IOCTL_IN},
        {TIOCGWINSZ, sizeof(struct winsize), IOCTL_OUT},
        {TIOCSWINSZ, sizeof(struct winsize), IOCTL_IN},
        {TIOCGPGRP, sizeof(uint32_t), IOCTL_OUT},
        {TIOCSPGRP, sizeof(uint32_t), IOCTL_IN},
        {TIOCGSID, sizeof(uint32_t), IOCTL_OUT},
        {FIONREAD, sizeof(uint32_t), IOCTL_OUT},
        {FIONBIO, sizeof(uint32_t), IOCTL_IN},
        {TIOCOUTQ, sizeof(uint32_t), IOCTL_OUT},
#ifdef TIOCGPTN
        {TIOCGPTN, sizeof(uint32_t), IOCTL_OUT},
        {TIOCSPTLCK, sizeof(uint32_t), IOCTL_IN},
#endif
    };
    for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
        if (layouts[i].cmd != cmd) {
            continue;
        }
        _Alignas(uint64_t) uint8_t data[sizeof(GuestTermios2)] = {0};
        unsigned size = layouts[i].size;
        unsigned direction = layouts[i].direction;
        if ((direction & IOCTL_IN) && !copy_from_user(cpu, data, arg, size)) {
            return -EFAULT;
        }
        int result = ioctl(fd, cmd, data);
        if (result < 0) {
            return -errno;
        }
        if ((direction & IOCTL_OUT) && !copy_to_user(cpu, arg, data, size)) {
            return -EFAULT;
        }
        return result;
    }
    switch (cmd) {
#ifdef TIOCGPTPEER
    case TIOCGPTPEER: {
        int result = ioctl(fd, cmd, linux_user_open_flags(arg, true));
        return result < 0 ? -errno : result;
    }
#endif
    case TCSBRK:
    case TCXONC:
    case TCFLSH:
    case TIOCSCTTY:
    case TIOCNOTTY:
    case FIOCLEX:
    case FIONCLEX: {
        int result = ioctl(fd, cmd, (unsigned long)arg);
        return result < 0 ? -errno : result;
    }
    default:
        return -ENOTTY;
    }
}
