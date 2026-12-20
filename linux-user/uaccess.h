#ifndef AEMU_LINUX_USER_UACCESS_H
#define AEMU_LINUX_USER_UACCESS_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct CPUState CPUState;

/* A file or socket transfer can stop at the first inaccessible page. */
size_t linux_user_io_limit(const CPUState* cpu);
void* linux_user_io_buffer(CPUState* cpu, uint64_t addr, size_t* size, bool write);

/* Translate a buffer for a host syscall. Write means the syscall writes to the guest. */
bool linux_user_buffer(CPUState* cpu, uint64_t addr, size_t size, bool write, void** host);
bool copy_from_user(CPUState* cpu, void* dest, uint64_t addr, size_t size);
bool copy_to_user(CPUState* cpu, uint64_t addr, const void* src, size_t size);
/* Copy a NUL-terminated pathname, or return a negative Linux errno. */
int copy_user_string(CPUState* cpu, uint64_t addr, char* dest, size_t size);
bool linux_user_in_directory(int dirfd, char* path, const char* directory);
int linux_user_openat(CPUState* cpu, int dirfd, char* path, unsigned flags, unsigned mode);
/* Operations on a directory entry itself must not follow /proc/self/exe. */
typedef enum LinuxPathOperation {
    LINUX_PATH_LOOKUP,
    LINUX_PATH_ENTRY,
} LinuxPathOperation;

/* Resolve an absolute path inside the interpreter prefix when applicable. */
void linux_user_resolve_path(CPUState* cpu, char path[PATH_MAX], LinuxPathOperation op);
int copy_user_link(CPUState* cpu, int dirfd, uint64_t addr, char path[PATH_MAX],
                   const char** exe);
int copy_user_path(CPUState* cpu, int dirfd, uint64_t addr, char path[PATH_MAX],
                   LinuxPathOperation op);
/* Every byte must have all requested Linux PROT_* permissions. */
bool linux_user_range_access(CPUState* cpu, uint64_t addr, size_t size, unsigned prot);

int linux_user_uname(CPUState* cpu, uint64_t addr);
int64_t linux_user_getcwd(CPUState* cpu, uint64_t addr, uint64_t size);
int64_t linux_user_getrandom(CPUState* cpu, uint64_t addr, size_t size, unsigned flags);
int linux_user_fstat(CPUState* cpu, int fd, uint64_t addr, bool abi32);
int linux_user_fstatat(CPUState* cpu, int fd, uint64_t name, uint64_t addr, int flags, bool abi32);
int linux_user_statx(CPUState* cpu, int fd, uint64_t name, int flags, unsigned mask, uint64_t addr);
int64_t linux_user_readlinkat(CPUState* cpu, int fd, uint64_t name, uint64_t dest,
                              uint64_t size);
int linux_user_prlimit64(CPUState* cpu, int pid, unsigned resource,
                         uint64_t new_addr, uint64_t old_addr);
int linux_user_clock_gettime(CPUState* cpu, int clock, uint64_t addr, bool time64);
int linux_user_gettimeofday(CPUState* cpu, uint64_t addr, uint64_t zone, bool time64);
int linux_user_write_time(CPUState* cpu, uint64_t addr, bool wide, int64_t sec, int64_t subsec);
int linux_user_clock_getres(CPUState* cpu, int clock, uint64_t addr, bool wide);
int linux_user_sleep(CPUState* cpu, int clock, int flags, uint64_t req, uint64_t rem, bool wide);
int linux_user_futex(CPUState* cpu, const uint64_t args[6], bool wide);
int linux_user_timerfd(CPUState* cpu, int fd, int flags, uint64_t value, uint64_t old,
                       bool set, bool wide);
int linux_user_epoll_ctl(CPUState* cpu, int epfd, int op, int fd, uint64_t event);
int linux_user_epoll_wait(CPUState* cpu, int epfd, uint64_t events, int count, int timeout,
                          uint64_t ts, uint64_t mask, uint64_t mask_size);
int linux_user_fd_pair(CPUState* cpu, uint64_t addr, int fd[2]);
int linux_user_pipe2(CPUState* cpu, uint64_t addr, int flags);
int64_t linux_user_times(CPUState* cpu, uint64_t addr, bool abi32);
int linux_user_getrusage(CPUState* cpu, int who, uint64_t addr, bool abi32);
int linux_user_sysinfo(CPUState* cpu, uint64_t addr, bool abi32);
int64_t linux_user_getdents64(CPUState* cpu, int fd, uint64_t addr, unsigned size);
struct iovec;
int linux_user_import_iov(CPUState* cpu, struct iovec** out, uint64_t addr,
                          uint64_t count, bool abi32, bool writing);
int64_t linux_user_iov(CPUState* cpu, int fd, uint64_t addr, int count, bool abi32,
                       bool writing, bool positioned, int64_t offset);
int linux_user_args32(CPUState* cpu, uint64_t addr, uint64_t args[6], unsigned count);
int linux_user_select(CPUState* cpu, const uint64_t args[6], bool abi32, bool pselect, bool wide);
int linux_user_poll(CPUState* cpu, uint64_t addr, unsigned count, int timeout,
                    uint64_t ts, bool time64, uint64_t mask, uint64_t mask_size);
int linux_user_fcntl(CPUState* cpu, int fd, int cmd, uint64_t arg, bool abi32, bool wide);
int linux_user_ioctl(CPUState* cpu, int fd, unsigned cmd, uint64_t arg);

#endif
