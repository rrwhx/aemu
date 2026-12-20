#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "linux-user/interp.h"
#include "exec/target.h"
#include "exec/interp-cpu.h"
#include "exec/exec-events.h"
#include "uaccess.h"
#include "abi.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

_Noreturn void linux_user_deliver_signal(int sig) {
    /* Linux-user implements the default guest disposition. */
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(sig, &action, NULL);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, sig);
    sigprocmask(SIG_UNBLOCK, &mask, NULL);
    raise(sig);
    _Exit(128 + sig);
}

int linux_user_uname(CPUState* cpu, uint64_t addr) {
    struct utsname u;
    if (uname(&u) < 0) {
        return -errno;
    }
    memset(u.machine, 0, sizeof(u.machine));
    memcpy(u.machine, interp_target.linux_machine, strlen(interp_target.linux_machine));
    return copy_to_user(cpu, addr, &u, sizeof(u)) ? 0 : -EFAULT;
}

unsigned linux_user_open_flags(unsigned flags, bool to_host) {
    /* AArch64 retains the ARM assignment of these four open flags. */
#ifdef TARGET_AARCH64
    const unsigned guest[] = {040000, 0100000, 0200000, 0400000};
#else
    const unsigned guest[] = {0200000, 0400000, 040000, 0100000};
#endif
#if defined(__aarch64__) || defined(__arm__)
    const unsigned largefile = 0400000;
#else
    const unsigned largefile = 0100000;
#endif
    const unsigned host[] = {O_DIRECTORY, O_NOFOLLOW, O_DIRECT, largefile};
    const unsigned* from = to_host ? guest : host;
    const unsigned* to = to_host ? host : guest;
    unsigned translated = 0;
    for (unsigned i = 0; i < sizeof(guest) / sizeof(guest[0]); i++) {
        if (flags & from[i]) {
            translated |= to[i];
        }
    }
    return (flags & ~(from[0] | from[1] | from[2] | from[3])) | translated;
}

int64_t linux_user_getcwd(CPUState* cpu, uint64_t addr, uint64_t size) {
    char path[PATH_MAX];
    size_t capacity = size < sizeof(path) ? size : sizeof(path);
    long count = syscall(SYS_getcwd, path, capacity);
    if (count < 0) {
        return -errno;
    }
    return copy_to_user(cpu, addr, path, count) ? count : -EFAULT;
}

int64_t linux_user_getrandom(CPUState* cpu, uint64_t addr, size_t size, unsigned flags) {
    void* host;
    if (!linux_user_buffer(cpu, addr, size, true, &host)) {
        return -EFAULT;
    }
    ssize_t count = getrandom(host, size, flags);
    return count < 0 ? -errno : count;
}

int64_t linux_user_readlinkat(CPUState* cpu, int fd, uint64_t name, uint64_t dest,
                              uint64_t size) {
    if (!name || !dest) {
        return -EFAULT;
    }
    if (!size || size > INT32_MAX) {
        return -EINVAL;
    }
    char path[PATH_MAX];
    const char* exe;
    int status = copy_user_link(cpu, fd, name, path, &exe);
    if (status) {
        return status;
    }
    if (exe) {
        size_t len = strnlen(exe, size);
        return copy_to_user(cpu, dest, exe, len) ? (int64_t)len : -EFAULT;
    }
    char target[PATH_MAX];
    size_t capacity = size < sizeof(target) ? size : sizeof(target);
    ssize_t count = readlinkat(fd, path, target, capacity);
    if (count < 0) {
        return -errno;
    }
    return copy_to_user(cpu, dest, target, count) ? count : -EFAULT;
}

static int write_limit64(CPUState* cpu, uint64_t addr, const struct rlimit64* limit) {
    uint64_t guest_limit[] = {htole64(limit->rlim_cur), htole64(limit->rlim_max)};
    return copy_to_user(cpu, addr, guest_limit, sizeof(guest_limit)) ? 0 : -EFAULT;
}

int linux_user_prlimit64(CPUState* cpu, int pid, unsigned resource,
                         uint64_t new_addr, uint64_t old_addr) {
    struct rlimit64 requested, previous;
    if (new_addr) {
        uint64_t guest_limit[2];
        if (!copy_from_user(cpu, guest_limit, new_addr, sizeof(guest_limit))) {
            return -EFAULT;
        }
        requested.rlim_cur = le64toh(guest_limit[0]);
        requested.rlim_max = le64toh(guest_limit[1]);
    }
    if (prlimit64(pid, resource, new_addr ? &requested : NULL,
                  old_addr ? &previous : NULL) < 0) {
        return -errno;
    }
    return old_addr ? write_limit64(cpu, old_addr, &previous) : 0;
}

int linux_user_write_time(CPUState* cpu, uint64_t addr, bool time64,
                          int64_t seconds, int64_t fraction) {
    if (time64) {
        uint64_t words[] = {htole64(seconds), htole64(fraction)};
        return copy_to_user(cpu, addr, words, sizeof(words)) ? 0 : -EFAULT;
    }
    uint32_t words[] = {htole32(seconds), htole32(fraction)};
    return copy_to_user(cpu, addr, words, sizeof(words)) ? 0 : -EFAULT;
}

int linux_user_clock_gettime(CPUState* cpu, int clock, uint64_t addr, bool time64) {
    if (clock == CLOCK_MONOTONIC) {
        uint64_t ns = linux_user_clock_ns(cpu);
        return linux_user_write_time(cpu, addr, time64, ns / 1000000000, ns % 1000000000);
    }
    struct timespec ts;
    if (clock_gettime(clock, &ts) < 0) {
        return -errno;
    }
    if (interp_uses_icount(cpu)) {
        bool cpu_time = clock == CLOCK_PROCESS_CPUTIME_ID || clock == CLOCK_THREAD_CPUTIME_ID;
        uint64_t ns = cpu_time ? guest_icount_ns(cpu->runtime.icount, cpu->runtime.user.icount.shift, 0)
                               : linux_user_clock_ns(cpu);
        ts.tv_sec = ns / 1000000000;
        ts.tv_nsec = ns % 1000000000;
    }
    return linux_user_write_time(cpu, addr, time64, ts.tv_sec, ts.tv_nsec);
}

int linux_user_gettimeofday(CPUState* cpu, uint64_t addr, uint64_t zone, bool time64) {
    struct timeval tv;
    struct timezone tz = {0};
    if (interp_uses_icount(cpu)) {
        uint64_t ns = linux_user_clock_ns(cpu);
        tv.tv_sec = ns / 1000000000;
        tv.tv_usec = (ns % 1000000000) / 1000;
    } else if (gettimeofday(&tv, &tz) < 0) {
        return -errno;
    }
    if (addr && linux_user_write_time(cpu, addr, time64, tv.tv_sec, tv.tv_usec)) {
        return -EFAULT;
    }
    if (zone) {
        uint32_t words[] = {htole32(tz.tz_minuteswest), htole32(tz.tz_dsttime)};
        if (!copy_to_user(cpu, zone, words, sizeof(words))) {
            return -EFAULT;
        }
    }
    return 0;
}
