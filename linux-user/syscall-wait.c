#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-cpu.h"
#include "exec/exec-events.h"
#include "linux-user/interp.h"
#include "mmap.h"
#include "uaccess.h"

#include <linux/futex.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>

#define NS_PER_SEC UINT64_C(1000000000)

/* i386 has both time32 and time64 entry points, including via int 0x80. */
static int read_timespec(CPUState* cpu, uint64_t addr, bool wide, struct timespec* ts) {
    unsigned width = wide ? 8 : 4;
    uint8_t raw[16];
    if (!copy_from_user(cpu, raw, addr, 2 * width)) {
        return -EFAULT;
    }
    uint64_t sec = ldn_le_p(raw, width);
    uint64_t ns = ldn_le_p(raw + width, width);
    if (sec > (wide ? INT64_MAX : INT32_MAX) || ns >= NS_PER_SEC) {
        return -EINVAL;
    }
    *ts = (struct timespec){.tv_sec = sec, .tv_nsec = ns};
    return 0;
}

int linux_user_clock_getres(CPUState* cpu, int clock, uint64_t addr, bool wide) {
    struct timespec res;
    if (clock_getres(clock, &res) < 0) {
        return -errno;
    }
    return addr ? linux_user_write_time(cpu, addr, wide, res.tv_sec, res.tv_nsec) : 0;
}

static uint64_t duration_ns(const struct timespec* ts) {
    return ts->tv_sec > (UINT64_MAX - ts->tv_nsec) / NS_PER_SEC ? UINT64_MAX : ts->tv_sec * NS_PER_SEC + ts->tv_nsec;
}

/* A timeout consumes guest time but retires no instructions. Count the
 * requested duration once, independent of host scheduling delays. */
static void advance_sleep(CPUState* cpu, uint64_t ns) {
    LinuxUserState* user = &cpu->runtime.user;
    if (user->icount.enabled) {
        user->sleep_ns = exec_icount_after(user->sleep_ns, ns);
    }
}

static uint64_t wait_ns(int ms, const struct timespec* ts) {
    return ts ? duration_ns(ts) : ms > 0 ? ms * UINT64_C(1000000)
                                         : 0;
}

static int sleep_until(CPUState* cpu, int clock, int flags, const struct timespec* req,
                       struct timespec* rem) {
    if (interp_uses_icount(cpu)) {
        if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME && clock != CLOCK_BOOTTIME) {
            return -EINVAL;
        }
        uint64_t delta = duration_ns(req);
        if (flags & TIMER_ABSTIME) {
            uint64_t now = linux_user_clock_ns(cpu);
            delta = delta > now ? delta - now : 0;
        }
        advance_sleep(cpu, delta);
        return 0;
    }
    /* libc returns a positive errno for clock_nanosleep. */
    return -clock_nanosleep(clock, flags, req, rem);
}

int linux_user_sleep(CPUState* cpu, int clock, int flags, uint64_t req, uint64_t rem, bool wide) {
    struct timespec delay, left;
    int ret = read_timespec(cpu, req, wide, &delay);
    if (ret) {
        return ret;
    }
    ret = sleep_until(cpu, clock, flags, &delay, &left);
    if (ret == -EINTR && !(flags & TIMER_ABSTIME) && rem &&
        linux_user_write_time(cpu, rem, wide, left.tv_sec, left.tv_nsec)) {
        return -EFAULT;
    }
    return ret;
}

int linux_user_futex(CPUState* cpu, const uint64_t args[6], bool wide) {
    uint64_t addr = linux_user_untag_address(cpu, args[0]);
    int op = args[1], cmd = op & FUTEX_CMD_MASK;
    bool absolute = cmd == FUTEX_WAIT_BITSET;
    if ((op & FUTEX_CLOCK_REALTIME) && !absolute) {
        return -ENOSYS;
    }
    if (cmd != FUTEX_WAIT && !absolute && cmd != FUTEX_WAKE && cmd != FUTEX_WAKE_BITSET) {
        return -ENOSYS;
    }
    if ((addr & 3) || ((absolute || cmd == FUTEX_WAKE_BITSET) && !(uint32_t)args[5])) {
        return -EINVAL;
    }
    uint32_t word;
    if (!copy_from_user(cpu, &word, addr, sizeof(word))) {
        return -EFAULT;
    }
    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        return 0; /* No other guest thread can be queued here. */
    }
    struct timespec timeout;
    if (args[3]) {
        int ret = read_timespec(cpu, args[3], wide, &timeout);
        if (ret) {
            return ret;
        }
    }
    if (le32_to_cpu(word) != (uint32_t)args[2]) {
        return -EAGAIN;
    }
    if (!args[3]) {
        return -EDEADLK; /* An unbounded wait has no possible guest waker. */
    }
    int clock = op & FUTEX_CLOCK_REALTIME ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    int ret = sleep_until(cpu, clock, absolute ? TIMER_ABSTIME : 0, &timeout, NULL);
    return ret ? ret : -ETIMEDOUT;
}

int linux_user_timerfd(CPUState* cpu, int fd, int flags, uint64_t value, uint64_t old,
                       bool set, bool wide) {
    struct itimerspec spec, previous;
    unsigned stride = wide ? 16 : 8;
    if (set) {
        int error = read_timespec(cpu, value, wide, &spec.it_interval);
        if (!error) {
            error = read_timespec(cpu, value + stride, wide, &spec.it_value);
        }
        if (error) {
            return error;
        }
        /* File descriptor timers run on host clocks. Do not pass an
         * instruction-clock epoch to a host absolute timer. */
        if (interp_uses_icount(cpu) && (flags & TFD_TIMER_ABSTIME)) {
            return -EOPNOTSUPP;
        }
        if (timerfd_settime(fd, flags, &spec, old ? &previous : NULL) < 0) {
            return -errno;
        }
        if (!old) {
            return 0;
        }
    } else if (timerfd_gettime(fd, &previous) < 0) {
        return -errno;
    }
    const struct timespec *interval = &previous.it_interval, *time = &previous.it_value;
    if (!wide && (interval->tv_sec > INT32_MAX || time->tv_sec > INT32_MAX)) {
        return -EOVERFLOW;
    }
    int ret = linux_user_write_time(cpu, old, wide, interval->tv_sec, interval->tv_nsec);
    return ret ? ret : linux_user_write_time(cpu, old + stride, wide, time->tv_sec, time->tv_nsec);
}

/* Guest signals are synchronous. Never install a guest mask on the host. */
static int check_sigmask(CPUState* cpu, uint64_t mask, uint64_t size) {
    uint64_t set;
    if (!mask) {
        return 0;
    }
    if (size != sizeof(set)) {
        return -EINVAL;
    }
    return copy_from_user(cpu, &set, mask, sizeof(set)) ? 0 : -EFAULT;
}

/* pollfd has the same 32/16/16 layout on all five guest ABIs. Only
 * revents is an output. The kernel ppoll ABI also writes the time left. */
int linux_user_poll(CPUState* cpu, uint64_t addr, unsigned count, int timeout,
                    uint64_t ts, bool time64, uint64_t mask, uint64_t mask_size) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) || count > limit.rlim_cur) {
        return -EINVAL;
    }
    struct timespec remaining;
    if (ts) {
        int error = read_timespec(cpu, ts, time64, &remaining);
        if (error) {
            return error;
        }
    }
    int error = check_sigmask(cpu, mask, mask_size);
    if (error) {
        return error;
    }
    struct pollfd* fds = calloc(count, sizeof(*fds));
    if (count && !fds) {
        return -ENOMEM;
    }
    int result = -EFAULT;
    if (!copy_from_user(cpu, fds, addr, count * sizeof(*fds))) {
        goto out;
    }
    for (unsigned i = 0; i < count; i++) {
        fds[i].fd = le32_to_cpu(fds[i].fd);
        fds[i].events = le16_to_cpu(fds[i].events);
    }
    uint64_t ns = wait_ns(timeout, ts ? &remaining : NULL);
    result = ts ? syscall(SYS_ppoll, fds, count, &remaining, NULL, sizeof(uint64_t))
                : poll(fds, count, timeout);
    if (result < 0) {
        result = -errno;
    } else {
        if (!result) {
            advance_sleep(cpu, ns);
        }
        for (unsigned i = 0; i < count; i++) {
            uint16_t events = cpu_to_le16(fds[i].revents);
            uint64_t dest = addr + i * sizeof(*fds) + offsetof(struct pollfd, revents);
            if (!copy_to_user(cpu, dest, &events, sizeof(events))) {
                result = -EFAULT;
                break;
            }
        }
    }
    if (ts && (result >= 0 || result == -EINTR)) {
        linux_user_write_time(cpu, ts, time64, remaining.tv_sec, remaining.tv_nsec);
    }
out:
    free(fds);
    return result;
}

static int select_mask(CPUState* cpu, uint64_t addr, bool abi32) {
    unsigned width = abi32 ? 4 : 8;
    uint8_t raw[16];
    if (!copy_from_user(cpu, raw, addr, 2 * width)) {
        return -EFAULT;
    }
    return check_sigmask(cpu, ldn_le_p(raw, width), ldn_le_p(raw + width, width));
}

int linux_user_select(CPUState* cpu, const uint64_t args[6], bool abi32, bool pselect, bool wide) {
    int nfds = args[0];
    struct rlimit limit;
    if (nfds < 0 || getrlimit(RLIMIT_NOFILE, &limit) || nfds > limit.rlim_cur) {
        return -EINVAL;
    }
    struct timespec delay;
    if (args[4]) {
        int error = read_timespec(cpu, args[4], wide, &delay);
        if (error) {
            return error;
        }
        if (!pselect) {
            if (delay.tv_nsec >= 1000000) {
                return -EINVAL;
            }
            delay.tv_nsec *= 1000; /* select takes a timeval. */
        }
    }
    if (pselect && args[5]) {
        int error = select_mask(cpu, args[5], abi32);
        if (error) {
            return error;
        }
    }

    /* The little-endian bitmap is shared. Round up the final word separately
     * for the guest and the host, including i386 guests on LP64 hosts. */
    unsigned width = abi32 ? 4 : 8;
    size_t bytes = (nfds + 8 * width - 1) / (8 * width) * width;
    size_t stride = (bytes + sizeof(long) - 1) / sizeof(long) * sizeof(long);
    uint8_t* storage = calloc(3, stride);
    if (stride && !storage) {
        return -ENOMEM;
    }
    void* sets[3] = {0};
    int ret = -EFAULT;
    for (int i = 0; i < 3; i++) {
        if (args[i + 1] && bytes) {
            sets[i] = storage + i * stride;
            if (!copy_from_user(cpu, sets[i], args[i + 1], bytes)) {
                goto out;
            }
        }
    }
    uint64_t ns = args[4] ? duration_ns(&delay) : 0;
    ret = syscall(SYS_pselect6, nfds, sets[0], sets[1], sets[2], args[4] ? &delay : NULL, NULL);
    if (ret < 0) {
        ret = -errno;
    } else {
        if (!ret) {
            advance_sleep(cpu, ns);
        }
        for (int i = 0; i < 3; i++) {
            if (sets[i] && !copy_to_user(cpu, args[i + 1], sets[i], bytes)) {
                ret = -EFAULT;
                break;
            }
        }
    }
    if (args[4] && (ret >= 0 || ret == -EINTR)) {
        linux_user_write_time(cpu, args[4], wide, delay.tv_sec,
                              pselect ? delay.tv_nsec : delay.tv_nsec / 1000);
    }
out:
    free(storage);
    return ret;
}

/* Both x86 ABIs put the event payload at byte 4. Other targets align it to 8. */
#if defined(TARGET_I386) || defined(TARGET_X86_64)
enum { EVENT_DATA = 4 };
#else
enum { EVENT_DATA = 8 };
#endif
enum { EVENT_SIZE = EVENT_DATA + 8 };

int linux_user_epoll_ctl(CPUState* cpu, int epfd, int op, int fd, uint64_t event) {
    struct epoll_event ev = {0};
    if (op != EPOLL_CTL_DEL) {
        uint8_t raw[EVENT_SIZE];
        if (!copy_from_user(cpu, raw, event, sizeof(raw))) {
            return -EFAULT;
        }
        ev.events = ldl_le_p(raw);
        ev.data.u64 = ldq_le_p(raw + EVENT_DATA);
    }
    return epoll_ctl(epfd, op, fd, &ev) < 0 ? -errno : 0;
}

int linux_user_epoll_wait(CPUState* cpu, int epfd, uint64_t events, int count, int timeout,
                          uint64_t ts, uint64_t mask, uint64_t mask_size) {
    if (count <= 0 || count > INT_MAX / EVENT_SIZE) {
        return -EINVAL;
    }
    struct timespec delay;
    int ret = check_sigmask(cpu, mask, mask_size);
    if (!ret && ts) {
        ret = read_timespec(cpu, ts, true, &delay);
    }
    if (ret) {
        return ret;
    }
    struct epoll_event* host = malloc((size_t)count * sizeof(*host));
    if (!host) {
        return -ENOMEM;
    }
    if (ts) {
#ifdef SYS_epoll_pwait2
        ret = syscall(SYS_epoll_pwait2, epfd, host, count, &delay, NULL, sizeof(uint64_t));
#else
        ret = -1;
        errno = ENOSYS;
#endif
    } else {
        ret = epoll_wait(epfd, host, count, timeout);
    }
    if (ret < 0) {
        ret = -errno;
    } else if (!ret) {
        advance_sleep(cpu, wait_ns(timeout, ts ? &delay : NULL));
    }
    for (int i = 0; i < ret; i++) {
        uint8_t raw[EVENT_SIZE] = {0};
        stl_le_p(raw, host[i].events);
        stq_le_p(raw + EVENT_DATA, host[i].data.u64);
        if (!copy_to_user(cpu, events + i * EVENT_SIZE, raw, sizeof(raw))) {
            ret = -EFAULT;
            break;
        }
    }
    free(host);
    return ret;
}
