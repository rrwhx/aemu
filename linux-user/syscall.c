#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/stats.h"
#include "exec/plugin.h"
#include "hw/core/machine.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "linux-user/interp.h"
#include "linux-user/signal.h"
#include "uaccess.h"
#include "mmap.h"
#include "abi.h"
#include "exec/interp-control.h"
#include "exec/exec-events.h"
#include "exec/target.h"
#include "syscall-nr.h"
#include "arch-syscall.h"
#ifdef TARGET_I386
#include "i386/vm86.h"
#endif
#include "qemu/emu-utils.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(TARGET_RISCV64) || defined(TARGET_LOONGARCH64)
#include "linux-user/user.h"
#else
#include "exec/interp-memory.h"
#endif

static int get_limit32(CPUState* cpu, unsigned resource, uint64_t dest) {
    struct rlimit lim;
    if (getrlimit(resource, &lim) < 0) {
        return -errno;
    }
    uint32_t guest[] = {
        htole32(lim.rlim_cur < UINT32_MAX ? lim.rlim_cur : UINT32_MAX),
        htole32(lim.rlim_max < UINT32_MAX ? lim.rlim_max : UINT32_MAX),
    };
    return copy_to_user(cpu, dest, guest, sizeof(guest)) ? 0 : -EFAULT;
}

static int64_t path_syscall(CPUState* cpu, LinuxSyscall nr, int dirfd, uint64_t name,
                            unsigned flags, unsigned mode) {
    if (nr == SC_OPENAT) {
        flags = linux_user_open_flags(flags, true);
    }
    bool entry = nr == SC_UNLINKAT || (nr == SC_OPENAT && (flags & O_NOFOLLOW));
    char path[PATH_MAX];
    int status = copy_user_path(cpu, dirfd, name, path, entry ? LINUX_PATH_ENTRY : LINUX_PATH_LOOKUP);
    if (status) {
        return status;
    }
    switch (nr) {
    case SC_CHDIR:
        return host_result(chdir(path));
    case SC_FACCESSAT:
        return host_result(faccessat(dirfd, path, flags, 0));
    case SC_UNLINKAT:
        return host_result(unlinkat(dirfd, path, flags));
    case SC_OPENAT:
        return host_result(linux_user_openat(cpu, dirfd, path, flags, mode));
    default:
        abort();
    }
}

static int64_t file_offset(uint64_t low, uint64_t high, bool abi32) {
    return abi32 ? (high << 32) | (uint32_t)low : low;
}

/* Present the same single logical CPU across all five guest ABIs. */
static int guest_affinity(CPUState* cpu, int pid, uint64_t size, uint64_t mask, bool abi32) {
    unsigned width = abi32 ? 4 : 8;
    if (pid && pid != getpid()) {
        return -ESRCH;
    }
    if (!size || size % width) {
        return -EINVAL;
    }
    const uint64_t one = htole64(1);
    return copy_to_user(cpu, mask, &one, width) ? (int)width : -EFAULT;
}

static int64_t dispatch_syscall(CPUState* cpu, LinuxSyscall nr, const uint64_t args[6], bool abi32) {
    uint64_t a = args[0], b = args[1], c = args[2], d = args[3], e = args[4];

    switch (nr) {
    case SC_READ:
    case SC_WRITE:
    case SC_PREAD64:
    case SC_PWRITE64: {
        bool load = nr == SC_READ || nr == SC_PREAD64;
        size_t size = MIN(c, linux_user_io_limit(cpu));
        void* buf = linux_user_io_buffer(cpu, b, &size, load);
        if (size && !buf) {
            return -EFAULT;
        }
        if (nr == SC_READ || nr == SC_WRITE) {
            return host_result(load ? read(a, buf, size) : write(a, buf, size));
        }
        int64_t offset = file_offset(d, e, abi32);
        return host_result(load ? pread(a, buf, size, offset) : pwrite(a, buf, size, offset));
    }
    case SC_EXIT:
    case SC_EXIT_GROUP:
        interp_exit(cpu, a & 255);
    case SC_GETPID:
    case SC_SET_TID_ADDRESS:
        /* The guest runs a single thread. */
        return getpid();
    case SC_GETPPID:
        return getppid();
    case SC_GETTID:
        return syscall(SYS_gettid);
    case SC_GETUID:
        return getuid();
    case SC_GETGID:
        return getgid();
    case SC_GETEUID:
        return geteuid();
    case SC_GETEGID:
        return getegid();
    case SC_UMASK:
        return umask(a);
    case SC_UNAME:
        return linux_user_uname(cpu, a);
    case SC_RANDOM:
        return linux_user_getrandom(cpu, a, b, c);
    case SC_SCHED_YIELD:
        return host_result(sched_yield());
    case SC_SCHED_GETAFFINITY:
        return guest_affinity(cpu, a, b, c, abi32);
    case SC_GETCPU: {
        const uint32_t zero = 0;
        return (a && !copy_to_user(cpu, a, &zero, sizeof(zero))) ||
                       (b && !copy_to_user(cpu, b, &zero, sizeof(zero)))
                   ? -EFAULT
                   : 0;
    }
    case SC_TIME: {
        time_t now = interp_uses_icount(cpu) ? linux_user_clock_ns(cpu) / 1000000000 : time(NULL);
        uint64_t guest = htole64(now);
        if (a && !copy_to_user(cpu, a, &guest, abi32 ? 4 : 8)) {
            return -EFAULT;
        }
        return abi32 ? (int32_t)now : now;
    }
    case SC_NANOSLEEP:
        return linux_user_sleep(cpu, CLOCK_MONOTONIC, 0, a, b, !abi32);
    case SC_CLOCK_NANOSLEEP:
    case SC_CLOCK_NANOSLEEP_TIME64:
        return linux_user_sleep(cpu, a, b, c, d, !abi32 || nr == SC_CLOCK_NANOSLEEP_TIME64);
    case SC_CLOCK_GETRES:
    case SC_CLOCK_GETRES_TIME64:
        return linux_user_clock_getres(cpu, a, b, !abi32 || nr == SC_CLOCK_GETRES_TIME64);
    case SC_FUTEX:
    case SC_FUTEX_TIME64:
        return linux_user_futex(cpu, args, !abi32 || nr == SC_FUTEX_TIME64);
    case SC_CLOCK:
        return linux_user_clock_gettime(cpu, a, b, !abi32);
    case SC_CLOCK64:
        return linux_user_clock_gettime(cpu, a, b, true);
    case SC_GETTIMEOFDAY:
        return linux_user_gettimeofday(cpu, a, b, !abi32);
    case SC_GETCWD:
        return linux_user_getcwd(cpu, a, b);
    case SC_FSTAT:
        return linux_user_fstat(cpu, a, b, abi32);
    case SC_FSTATAT:
        return linux_user_fstatat(cpu, a, b, c, d, abi32);
    case SC_STATX:
        return linux_user_statx(cpu, a, b, c, d, e);
    case SC_READLINK:
        return linux_user_readlinkat(cpu, AT_FDCWD, a, b, c);
    case SC_READLINKAT:
        return linux_user_readlinkat(cpu, a, b, c, d);
    case SC_PRLIMIT64:
        return linux_user_prlimit64(cpu, a, b, c, d);
    case SC_RT_SIGACTION:
        return linux_user_sigaction(cpu, a, b, c, d, abi32);
    case SC_RT_SIGPROCMASK:
        return linux_user_sigprocmask(cpu, a, b, c, d);
    case SC_SIGALTSTACK:
        return linux_user_sigaltstack(cpu, a, b, abi32);
    case SC_BRK:
        return linux_user_brk(cpu, a);
    case SC_MPROTECT:
        return linux_user_mprotect(cpu, linux_user_untag_address(cpu, a), b, c);
    case SC_MUNMAP:
        return linux_user_munmap(cpu, linux_user_untag_address(cpu, a), b);
    case SC_MREMAP:
        return linux_user_mremap(cpu, linux_user_untag_address(cpu, a), b, c, d,
                                 linux_user_untag_address(cpu, e), abi32);
    case SC_MMAP:
        return linux_user_mmap(cpu, a, b, c, d, e, args[5]);
    case SC_MMAP2:
        /* mmap2 counts offsets in 4 KiB units. */
        return linux_user_mmap_abi(cpu, a, b, c, d, e, args[5] << 12, true);
    case SC_OLD_MMAP:
    case SC_OLD_SELECT: {
        uint64_t v[6] = {0};
        int err = linux_user_args32(cpu, a, v, nr == SC_OLD_MMAP ? 6 : 5);
        if (err) {
            return err;
        }
        if (nr == SC_OLD_SELECT) {
            return linux_user_select(cpu, v, true, false, false);
        }
        return linux_user_mmap_abi(cpu, v[0], v[1], v[2], v[3], v[4], v[5], true);
    }
    case SC_FCNTL:
    case SC_FCNTL64:
        return linux_user_fcntl(cpu, a, b, c, abi32, nr == SC_FCNTL64);
    case SC_IOCTL:
        return linux_user_ioctl(cpu, a, b, c);
    case SC_OPEN:
        return path_syscall(cpu, SC_OPENAT, AT_FDCWD, a, b, c);
    case SC_ACCESS:
        return path_syscall(cpu, SC_FACCESSAT, AT_FDCWD, a, b, 0);
    case SC_UNLINK:
        return path_syscall(cpu, SC_UNLINKAT, AT_FDCWD, a, 0, 0);
    case SC_FCHMOD:
        return host_result(fchmod(a, b));
    case SC_FSYNC:
        return host_result(fsync(a));
    case SC_FDATASYNC:
        return host_result(fdatasync(a));
    case SC_CHDIR:
        return path_syscall(cpu, nr, AT_FDCWD, a, 0, 0);
    case SC_FACCESSAT:
    case SC_UNLINKAT:
    case SC_OPENAT:
        return path_syscall(cpu, nr, a, b, c, d);
    case SC_FTRUNCATE:
        return host_result(ftruncate(a, abi32 ? (int32_t)b : (int64_t)b));
    case SC_CLOSE:
        return host_result(close(a));
    case SC_LSEEK: {
        int64_t offset = host_result(lseek(a, abi32 ? (int32_t)b : (int64_t)b, c));
        if (abi32 && offset > INT32_MAX) {
            return -EOVERFLOW;
        }
        return offset;
    }
    case SC_FTRUNCATE64:
        return host_result(ftruncate(a, file_offset(b, c, true)));
    case SC_LLSEEK: {
        int64_t offset = host_result(lseek(a, (b << 32) | c, e));
        if (offset < 0) {
            return offset;
        }
        uint64_t guest = htole64(offset);
        return copy_to_user(cpu, d, &guest, sizeof(guest)) ? 0 : -EFAULT;
    }
    case SC_SOCKETCALL:
    case SC_SOCKET:
    case SC_SOCKETPAIR:
    case SC_BIND:
    case SC_CONNECT:
    case SC_LISTEN:
    case SC_ACCEPT:
    case SC_ACCEPT4:
    case SC_GETSOCKNAME:
    case SC_GETPEERNAME:
    case SC_SHUTDOWN:
    case SC_SENDTO:
    case SC_RECVFROM:
    case SC_SENDMSG:
    case SC_RECVMSG:
    case SC_SETSOCKOPT:
    case SC_GETSOCKOPT:
        return linux_user_socket(cpu, nr, args, abi32);
    case SC_EVENTFD:
    case SC_EVENTFD2:
        return host_result(eventfd(a, nr == SC_EVENTFD ? 0 : b));
    case SC_TIMERFD_CREATE:
        return host_result(timerfd_create(a, b));
    case SC_TIMERFD_GETTIME:
    case SC_TIMERFD_GETTIME64:
        return linux_user_timerfd(cpu, a, 0, 0, b, false, !abi32 || nr == SC_TIMERFD_GETTIME64);
    case SC_TIMERFD_SETTIME:
    case SC_TIMERFD_SETTIME64:
        return linux_user_timerfd(cpu, a, b, c, d, true, !abi32 || nr == SC_TIMERFD_SETTIME64);
    case SC_EPOLL_CREATE:
        return (int)a > 0 ? host_result(epoll_create1(0)) : -EINVAL;
    case SC_EPOLL_CREATE1:
        return host_result(epoll_create1(a));
    case SC_EPOLL_CTL:
        return linux_user_epoll_ctl(cpu, a, b, c, d);
    case SC_EPOLL_WAIT:
        return linux_user_epoll_wait(cpu, a, b, c, d, 0, 0, 0);
    case SC_EPOLL_PWAIT:
    case SC_EPOLL_PWAIT2:
        return linux_user_epoll_wait(cpu, a, b, c, nr == SC_EPOLL_PWAIT ? (int)d : -1,
                                     nr == SC_EPOLL_PWAIT2 ? d : 0, e, args[5]);
    case SC_PIPE:
        return linux_user_pipe2(cpu, a, 0);
    case SC_PIPE2:
        return linux_user_pipe2(cpu, a, b);
    case SC_GETDENTS64:
        return linux_user_getdents64(cpu, a, b, c);
    case SC_READV:
    case SC_WRITEV:
    case SC_PREADV:
    case SC_PWRITEV:
        return linux_user_iov(cpu, a, b, c, abi32, nr == SC_WRITEV || nr == SC_PWRITEV,
                              nr == SC_PREADV || nr == SC_PWRITEV,
                              file_offset(d, e, abi32));
    case SC_SELECT:
    case SC_PSELECT6:
    case SC_PSELECT6_TIME64:
        return linux_user_select(cpu, args, abi32, nr != SC_SELECT,
                                 !abi32 || nr == SC_PSELECT6_TIME64);
    case SC_POLL:
        return linux_user_poll(cpu, a, b, c, 0, false, 0, 0);
    case SC_PPOLL:
    case SC_PPOLL64:
        return linux_user_poll(cpu, a, b, -1, c, !abi32 || nr == SC_PPOLL64, d, e);
    case SC_DUP:
        return host_result(dup(a));
    case SC_DUP2:
        return host_result(dup2(a, b));
    case SC_DUP3:
        return host_result(dup3(a, b, c));
    case SC_TIMES:
        return linux_user_times(cpu, a, abi32);
    case SC_GETRUSAGE:
        return linux_user_getrusage(cpu, a, b, abi32);
    case SC_SYSINFO:
        return linux_user_sysinfo(cpu, a, abi32);
#ifdef SYS_renameat2
    case SC_RENAMEAT2: {
        char old_path[PATH_MAX], new_path[PATH_MAX];
        int status = copy_user_path(cpu, a, b, old_path, LINUX_PATH_ENTRY);
        if (!status) {
            status = copy_user_path(cpu, c, d, new_path, LINUX_PATH_ENTRY);
        }
        return status ? status : host_result(renameat2(a, old_path, c, new_path, e));
    }
#endif
    case SC_UGETRLIMIT:
        return b ? get_limit32(cpu, a, b) : -EFAULT;
#if defined(TARGET_I386) || defined(TARGET_X86_64)
    case SC_SET_THREAD_AREA:
        return linux_user_set_thread_area(cpu, a);
    case SC_MODIFY_LDT:
        return (uint32_t)linux_user_modify_ldt(cpu, a, b, c);
#endif
#if defined(TARGET_X86_64)
    case SC_ARCH_PRCTL:
        return linux_user_arch_prctl(cpu, a, b);
    case SC_PKEY_MPROTECT:
        return linux_user_pkey_mprotect(cpu, linux_user_untag_address(cpu, a), b, c, (int32_t)d);
    case SC_PKEY_ALLOC:
        return linux_user_pkey_alloc(cpu, a, b);
    case SC_PKEY_FREE:
        return linux_user_pkey_free(cpu, (int32_t)a);
#endif
#if defined(TARGET_X86_64) || defined(TARGET_AARCH64) || defined(TARGET_RISCV64)
    case SC_MAP_SHADOW_STACK:
        return linux_user_map_shadow_stack(cpu, a, b, c);
#endif
#if defined(TARGET_AARCH64) || defined(TARGET_RISCV64)
    case SC_PRCTL:
        return linux_user_prctl(cpu, a, b, c, d, e);
#endif
#ifdef TARGET_RISCV64
    case SC_RISCV_HWPROBE:
        return riscv_linux_hwprobe(cpu_env(cpu), a, b, c, d, e);
    case SC_RISCV_FLUSH_ICACHE:
        /* The instruction cache validates the complete instruction word. */
        return (c & ~1UL) ? -EINVAL : 0;
#endif
    default:
        return -ENOSYS;
    }
}

static uint64_t perform_syscall(CPUState* cpu, uint64_t nr, const uint64_t args[6],
                                uint64_t* result, LinuxSyscallABI abi, uint64_t next_pc) {
    if (machine_is_core(interp_cpu_machine(cpu))) {
        LinuxSyscallFrame* call = &cpu->runtime.user.syscall;
        call->abi = abi;
        call->number = nr;
        memcpy(call->args, args, sizeof(call->args));
        cpu->runtime.stop = INTERP_STOP_SYSCALL;
        cpu->runtime.stop_detail = nr;
        return next_pc;
    }
    bool abi32 = interp_target.word_bits == 32 || abi == LINUX_SYSCALL_I386;
    qemu_log_mask(LOG_STRACE, "syscall %" PRIu64 " %#" PRIx64 " %#" PRIx64 " %#" PRIx64 " %#" PRIx64 " %#" PRIx64 " %#" PRIx64 "\n",
                  nr, args[0], args[1], args[2], args[3], args[4], args[5]);
    interp_plugin_syscall(nr, args);
    LinuxSyscall op = syscall_number(nr, abi32);
#ifdef TARGET_I386
    if (op == SC_VM86 || op == SC_VM86OLD) {
        bool legacy = op == SC_VM86OLD;
        return linux_user_vm86(cpu, legacy ? 1 : args[0], legacy ? args[0] : args[1],
                               next_pc, legacy);
    }
#endif
    if (op == SC_RT_SIGRETURN || op == SC_SIGRETURN) {
        if (!linux_user_arch_sigreturn(cpu, op == SC_SIGRETURN)) {
            cpu_user_signal(cpu, SIGSEGV);
        }
        return interp_current_pc(cpu);
    }
    int64_t value = dispatch_syscall(cpu, op, args, abi32);
    if (value == -ENOSYS) {
        qemu_log_mask(LOG_UNIMP, "unsupported %s syscall %" PRIu64 "\n",
                      abi32 ? "i386" : interp_target.linux_machine, nr);
    }
    interp_plugin_syscall_ret(nr, value);
    qemu_log_mask(LOG_STRACE, "syscall ret:%" PRIx64 "\n", (uint64_t)value);
    *result = interp_target.word_bits == 32 ? (uint32_t)value : value;
    return next_pc;
}

uint64_t linux_user_syscall(CPUState* cpu, LinuxSyscallABI abi, uint64_t next_pc) {
    INTERP_COUNT(cpu, syscalls);
    uint64_t* r = interp_gprs(cpu);
#if defined(TARGET_I386) || defined(TARGET_X86_64)
    if (abi == LINUX_SYSCALL_I386) {
        const uint64_t args[] = {
            (uint32_t)r[R_BX],
            (uint32_t)r[R_CX],
            (uint32_t)r[R_DX],
            (uint32_t)r[R_SI],
            (uint32_t)r[R_DI],
            (uint32_t)r[R_BP],
        };
        return perform_syscall(cpu, (uint32_t)r[R_AX], args, &r[R_AX], abi, next_pc);
    }
    const uint64_t args[] = {r[R_DI], r[R_SI], r[R_DX], r[10], r[8], r[9]};
    return perform_syscall(cpu, r[R_AX], args, &r[R_AX], abi, next_pc);
#else
    /* These ABIs return the result in the first of six consecutive argument registers. */
#if defined(TARGET_RISCV64)
    enum { number = 17,
           arg0 = 10 };
#elif defined(TARGET_LOONGARCH64)
    enum { number = 11,
           arg0 = 4 };
#elif defined(TARGET_AARCH64)
    enum { number = 8,
           arg0 = 0 };
#endif
    /* Snapshot the inputs before handing the overlapping result register
     * to the implementation, just as for the scattered x86 arguments. */
    uint64_t args[6];
    memcpy(args, &r[arg0], sizeof(args));
    return perform_syscall(cpu, r[number], args, &r[arg0], abi, next_pc);
#endif
}
