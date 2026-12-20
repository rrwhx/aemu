/* Freestanding Linux-user probes: no host or guest libc startup code. */
/* Linux syscall ABI, independent of the emulator and guest libc headers. */
#if defined(__i386__)
enum { NR_exit = 1,
       NR_write = 4,
       NR_uname = 122,
       NR_set_tid_address = 258,
       NR_getcwd = 183,
       NR_getpid = 20,
       NR_brk = 45,
       NR_mmap = 192,
       NR_munmap = 91,
       NR_mprotect = 125,
       NR_mremap = 163,
       NR_modify_ldt = 123,
       NR_rt_sigaction = 174,
       NR_rt_sigprocmask = 175,
       NR_sigaltstack = 186,
       NR_readlinkat = 305,
       NR_prlimit64 = 340,
       NR_clock_gettime = 265,
       NR_clock_gettime64 = 403,
       NR_openat = 295,
       NR_close = 6,
       NR_fstat = 197,
       NR_fstatat = 300,
       NR_statx = 383,
       NR_renameat2 = 353 };
#elif defined(__x86_64__)
enum { NR_exit = 60,
       NR_write = 1,
       NR_uname = 63,
       NR_set_tid_address = 218,
       NR_getcwd = 79,
       NR_getpid = 39,
       NR_brk = 12,
       NR_mmap = 9,
       NR_munmap = 11,
       NR_mprotect = 10,
       NR_mremap = 25,
       NR_rt_sigaction = 13,
       NR_rt_sigprocmask = 14,
       NR_sigaltstack = 131,
       NR_readlinkat = 267,
       NR_prlimit64 = 302,
       NR_clock_gettime = 228,
       NR_openat = 257,
       NR_close = 3,
       NR_fstat = 5,
       NR_fstatat = 262,
       NR_statx = 332,
       NR_renameat2 = 316 };
#else
enum { NR_exit = 93,
       NR_write = 64,
       NR_uname = 160,
       NR_set_tid_address = 96,
       NR_getcwd = 17,
       NR_getpid = 172,
       NR_brk = 214,
       NR_mmap = 222,
       NR_munmap = 215,
       NR_mprotect = 226,
       NR_mremap = 216,
       NR_rt_sigaction = 134,
       NR_rt_sigprocmask = 135,
       NR_sigaltstack = 132,
       NR_readlinkat = 78,
       NR_prlimit64 = 261,
       NR_renameat2 = 276,
       NR_clock_gettime = 113,
       NR_gettimeofday = 169,
       NR_openat = 56,
       NR_close = 57,
       NR_fstat = 80,
       NR_fstatat = 79,
       NR_statx = 291 };
#endif
enum { EBADF = 9,
       ENOMEM = 12,
       EACCES = 13,
       EFAULT = 14,
       EEXIST = 17,
       EINVAL = 22,
       ERANGE = 34 };

static long call6(long nr, long a, long b, long c, long d, long e, long f) {
#if defined(__i386__)
    register long bp __asm__("ebp") = f;
    __asm__ volatile("int $0x80" : "+a"(nr) : "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "r"(bp)
                     : "memory", "cc");
    return nr;
#elif defined(__x86_64__)
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory", "cc");
    return nr;
#elif defined(__aarch64__)
    register long n __asm__("x8") = nr;
    register long r0 __asm__("x0") = a, r1 __asm__("x1") = b;
    register long r2 __asm__("x2") = c, r3 __asm__("x3") = d;
    register long r4 __asm__("x4") = e, r5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(n)
                     : "memory", "cc");
    return r0;
#else
    register long n __asm__("a7") = nr;
    register long r0 __asm__("a0") = a, r1 __asm__("a1") = b;
    register long r2 __asm__("a2") = c, r3 __asm__("a3") = d;
    register long r4 __asm__("a4") = e, r5 __asm__("a5") = f;
#ifdef __riscv
    __asm__ volatile("ecall" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(n)
                     : "memory");
#else
    __asm__ volatile("syscall 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(n)
                     : "memory");
#endif
    return r0;
#endif
}

static long call5(long nr, long a, long b, long c, long d, long e) {
    return call6(nr, a, b, c, d, e, 0);
}

static long call(long nr, long a, long b, long c, long d) {
    return call5(nr, a, b, c, d, 0);
}

#if defined(__i386__) || defined(__x86_64__)
static char signal_stack[16384] __attribute__((aligned(16)));
static volatile int signal_received;

static __attribute__((naked)) void signal_return(void) {
#ifdef __i386__
    __asm__("mov $173, %eax; int $0x80");
#else
    __asm__("mov $15, %eax; syscall");
#endif
}

static void handle_illegal(int sig, const unsigned int* info, void* context) {
    unsigned long where = (unsigned long)&sig;
    unsigned int mask[2] = {0};
#ifdef __i386__
    unsigned long* regs = (void*)((char*)context + 20);
    enum { AX = 11,
           PC = 14,
           ADDRESS = 12 };
#else
    unsigned long* regs = (void*)((char*)context + 40);
    enum { AX = 13,
           PC = 16,
           ADDRESS = 16 };
#endif
    const unsigned long* address = (const void*)((const char*)info + ADDRESS);
    signal_received = sig == 4 && info[0] == 4 && info[2] == 2 &&
                      *address == regs[PC] && regs[AX] == 0x31415926 &&
                      where >= (unsigned long)signal_stack &&
                      where < (unsigned long)signal_stack + sizeof(signal_stack) &&
                      !call(NR_rt_sigprocmask, 0, 0, (long)mask, sizeof(mask)) &&
                      mask[0] == ((1U << 3) | (1U << 9)) && !mask[1];
    regs[PC] += 2;
    regs[AX] = 0x27182818;
    __asm__ volatile("fninit; fldz" ::: "st");
}

#ifdef __i386__
static volatile int step_value;

static void handle_trap(int sig) {
    signal_received = sig == 5;
}

static void handle_single_step(int sig, const unsigned int* info, void* context) {
    unsigned long* regs = (void*)((char*)context + 20);
    signal_received = sig == 5 && info[2] == 2 && regs[12] == 1 && step_value == 1;
    regs[16] &= ~0x100;
}

static int probe_ldt(void) {
    static unsigned int value = 0x12345678;
    unsigned long desc[] = {3, (unsigned long)&value, sizeof(value) - 1, 1};
    unsigned long long table[4];
    if (call(NR_modify_ldt, 0, (long)table, sizeof(table), 0) ||
        call(NR_modify_ldt, 0x11, (long)desc, sizeof(desc), 0) ||
        call(NR_modify_ldt, 0, (long)table, sizeof(table), 0) != sizeof(table) ||
        table[0] || table[1] || table[2] || !table[3]) {
        return 0;
    }
    unsigned short saved_fs, selector = (3 << 3) | 7;
    unsigned int result;
    __asm__ volatile("movw %%fs,%0; movw %2,%%fs; movl %%fs:0,%1; movw %0,%%fs"
                     : "=&r"(saved_fs), "=&r"(result) : "r"(selector) : "memory");
    desc[1] = desc[2] = 0;
    desc[3] = 0x28;
    return result == value && !call(NR_modify_ldt, 0x11, (long)desc, sizeof(desc), 0) &&
           call(NR_modify_ldt, 0, (long)table, sizeof(table), 0) == sizeof(table) && !table[3];
}
#endif

static int probe_signal_context(void) {
    unsigned long stack[3] = {(unsigned long)signal_stack, 0, sizeof(signal_stack)};
    unsigned long action[] = {(unsigned long)handle_illegal, 0x0c000004,
                              (unsigned long)signal_return, 1UL << 9, 0};
    unsigned int mask[2] = {1};
    unsigned long result;
    unsigned char carry;
    double fp;
    if (call(NR_sigaltstack, (long)stack, 0, 0, 0) ||
        call(NR_rt_sigaction, 4, (long)action, 0, 8)) {
        return 0;
    }
    __asm__ volatile("fninit; fld1; stc; ud2; setc %1; fstpl %2"
                     : "=a"(result), "=qm"(carry), "=m"(fp) : "0"(0x31415926)
                     : "cc", "st", "memory");
    if (!signal_received || result != 0x27182818 || !carry || fp != 1.0 ||
        call(NR_rt_sigprocmask, 0, 0, (long)mask, sizeof(mask)) || mask[0] || mask[1]) {
        return 0;
    }
#ifdef __i386__
    /* i386 also uses the non-RT frame and a kernel-provided return trampoline. */
    action[0] = (unsigned long)handle_trap;
    action[1] = action[2] = action[3] = 0;
    signal_received = 0;
    if (call(NR_rt_sigaction, 5, (long)action, 0, 8)) {
        return 0;
    }
    __asm__ volatile("int3" : "=a"(result) : "0"(0x31415926) : "memory", "cc");
    if (!signal_received || result != 0x31415926) {
        return 0;
    }
    action[0] = (unsigned long)handle_single_step;
    action[1] = 0x04000004;
    action[2] = (unsigned long)signal_return;
    if (call(NR_rt_sigaction, 5, (long)action, 0, 8)) {
        return 0;
    }
    signal_received = 0;
    __asm__ volatile("pushf; orl $0x100,(%%esp); popf; movl $1,%0; movl $0,%0"
                     : "=m"(step_value)::"cc", "memory");
    if (!signal_received) {
        return 0;
    }
#endif
    return 1;
}
#else
static char signal_stack[16384] __attribute__((aligned(16)));
static volatile int signal_received;

static void handle_illegal(int sig, const unsigned int* info, void* context) {
    unsigned long* regs = (void*)((char*)context + 176);
    const unsigned long* address = (const void*)((const char*)info + 16);
    unsigned long marker = (unsigned long)&sig;
    unsigned int mask[2] = {0};
#ifdef __aarch64__
    enum { RESULT = 1,
           PC = 33,
           CODE = 1 };
#elif defined(__riscv)
    enum { RESULT = 10,
           PC = 0,
           CODE = 1 };
#else
    enum { RESULT = 5,
           PC = 0,
           CODE = 0 };
#endif
    signal_received = sig == 4 && info[0] == 4 && info[2] == CODE &&
                      *address == regs[PC] && regs[RESULT] == 0x31415926 &&
                      marker >= (unsigned long)signal_stack &&
                      marker < (unsigned long)signal_stack + sizeof(signal_stack) &&
                      !call(NR_rt_sigprocmask, 0, 0, (long)mask, sizeof(mask)) &&
                      mask[0] == ((1U << 3) | (1U << 9)) && !mask[1];
    regs[PC] += 4;
    regs[RESULT] = 0x27182818;
}

static int probe_signal_context(void) {
    unsigned long stack[3] = {(unsigned long)signal_stack, 0, sizeof(signal_stack)};
    unsigned long action[] = {(unsigned long)handle_illegal, 0x08000004,
#ifdef __aarch64__
                              0, /* AArch64 rt_sigaction includes sa_restorer. */
#endif
                              1UL << 9};
    unsigned int mask[2] = {1};
    if (call(NR_sigaltstack, (long)stack, 0, 0, 0) ||
        call(NR_rt_sigaction, 4, (long)action, 0, 8)) {
        return 0;
    }
#ifdef __aarch64__
    register unsigned long result __asm__("x0") = 0x31415926;
    __asm__ volatile(".inst 0" : "+r"(result)::"memory");
#elif defined(__riscv)
    register unsigned long result __asm__("a0") = 0x31415926;
    __asm__ volatile(".word 0" : "+r"(result)::"memory");
#else
    register unsigned long result __asm__("a0") = 0x31415926;
    __asm__ volatile(".word 0xffffffff" : "+r"(result)::"memory");
#endif
    return signal_received && result == 0x27182818 &&
           !call(NR_rt_sigprocmask, 0, 0, (long)mask, sizeof(mask)) && !mask[0] && !mask[1];
}
#endif

#ifdef __x86_64__
static long call_i386(long nr, long a, long b, long c, long d, long e, long f) {
    register long bp __asm__("rbp") = f;
    __asm__ volatile("int $0x80" : "+a"(nr) : "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "r"(bp)
                     : "r8", "r9", "r10", "r11", "memory", "cc");
    return nr;
}

static int probe_compat_syscalls(void) {
    static unsigned pair[2], args[4] = {1, 1, 0, 0};
    static long long ts[2] = {0, 0};
    args[3] = (unsigned long)pair;
    if (call_i386(102, 8, (long)args, 0, 0, 0, 0) ||
        call_i386(6, pair[0], 0, 0, 0, 0, 0) || call_i386(6, pair[1], 0, 0, 0, 0, 0) ||
        call_i386(407, 1, 0, (long)ts, 0, 0, 0) ||
        call_i386(422, (long)pair, 0, pair[0], (long)ts, 0, 0) != -110) {
        return 0;
    }
    static int timestamp[3] = {0, 0, 123};
    static unsigned char stat64[97] = {[96] = 0xaa};
    if (call_i386(20, 0, 0, 0, 0, 0, 0) != call(NR_getpid, 0, 0, 0, 0) ||
        call_i386(265, 1, (long)timestamp, 0, 0, 0, 0) || timestamp[2] != 123 ||
        call_i386(197, 1, (long)stat64, 0, 0, 0, 0) || stat64[96] != 0xaa ||
        call_i386(6, -1, 0, 0, 0, 0, 0) != -9) {
        return 0;
    }
    long addr = call_i386(192, 0, 4096, 3, 0x22, -1, 0);
    if (addr < 4096 || (unsigned long)addr >= (1UL << 32)) {
        return 0;
    }
    *(volatile int*)addr = 37;
    long moved = call_i386(163, addr, 4096, 8192, 1, 0, 0);
    return moved >= 4096 && (unsigned long)moved < (1UL << 32) - 8191 &&
           *(volatile int*)moved == 37 && !call_i386(91, moved, 8192, 0, 0, 0, 0);
}
#endif

static int probe_mappings(int execute) {
    enum { PAGE = 4096,
           READ = 1,
           WRITE = 2,
           EXEC = 4,
           SHARED = 1,
           PRIVATE = 2,
           FIXED = 0x10,
           ANON = 0x20,
           NOREPLACE = 0x100000,
           MAYMOVE = 1,
           REMAP_FIXED = 2 };
#if defined(__i386__)
    const long base = 0x30000000;
    const long offset = 1; /* mmap2 uses 4 KiB units. */
#else
    const long base = 0x200000000L;
    const long offset = PAGE;
#endif
    long flags = PRIVATE | ANON | NOREPLACE;
    if (call6(NR_mmap, base, 3 * PAGE, READ | WRITE, flags, -1, 0) != base ||
        call6(NR_mmap, base, PAGE, READ, flags, -1, 0) != -EEXIST) {
        return 0;
    }
    volatile char* first = (void*)base;
    volatile char* third = (void*)(base + 2 * PAGE);
    *first = 'a';
    *third = 'c';
    long edge = base + PAGE - 4;
    *(volatile char*)edge = 'b';
    if (call(NR_mprotect, base + PAGE, PAGE, READ, 0) ||
        call(NR_uname, edge, 0, 0, 0) != -EFAULT || *(volatile char*)edge != 'b' ||
        call(NR_mprotect, base, PAGE, READ, 0) ||
        call(NR_getcwd, base, PAGE, 0, 0) != -EFAULT || *first != 'a' ||
        call(NR_munmap, base + PAGE, PAGE, 0, 0) ||
        call(NR_mprotect, base, 3 * PAGE, READ, 0) != -ENOMEM || *third != 'c') {
        return 0;
    }
    long file = call6(NR_mmap, base + PAGE, PAGE, READ, SHARED | FIXED, 0, offset);
    if (file != base + PAGE || *(const char*)file != 'f' ||
        call(NR_mprotect, base, 2 * PAGE, READ | WRITE, 0) != -EACCES ||
        call(NR_getcwd, base, PAGE, 0, 0) != -EFAULT) {
        return 0;
    }
    long dest = base + 8 * PAGE;
    if (call5(NR_mremap, base + 2 * PAGE, PAGE, 2 * PAGE, MAYMOVE | REMAP_FIXED, dest) != dest ||
        *(const char*)dest != 'c' || *((const char*)dest + PAGE) != 0 ||
        call(NR_getcwd, base + 2 * PAGE, PAGE, 0, 0) != -EFAULT) {
        return 0;
    }
#if defined(__i386__) || defined(__x86_64__)
    *(volatile unsigned char*)dest = 0xc3; /* ret */
#elif defined(__aarch64__)
    *(volatile unsigned int*)dest = 0xd65f03c0; /* ret */
#elif defined(__riscv)
    *(volatile unsigned int*)dest = 0x00008067; /* ret */
#else
    *(volatile unsigned int*)dest = 0x4c000020; /* jirl $zero, $ra, 0 */
#endif
    if (execute && call(NR_mprotect, dest, PAGE, EXEC, 0)) {
        return 0;
    }
    ((void (*)(void))dest)();
    if (call(NR_munmap, dest, 2 * PAGE, 0, 0) ||
        call5(NR_mremap, base, 3 * PAGE, 3 * PAGE, MAYMOVE | REMAP_FIXED, dest) != dest ||
        *(const char*)dest != 'a' || *((const char*)dest + PAGE) != 'f' ||
        call(NR_mprotect, dest + 2 * PAGE, PAGE, READ, 0) != -ENOMEM ||
        call(NR_mprotect, base, PAGE, READ, 0) != -ENOMEM) {
        return 0;
    }
    return call(NR_munmap, dest, 3 * PAGE, 0, 0) == 0;
}

static int probe_getcwd(void) {
    char path[512];
    long count = call(NR_getcwd, (long)path, sizeof(path), 0, 0);
    if (count < 2 || count > sizeof(path) || path[0] != '/') {
        return 0;
    }
    long end = 0;
    while (end < count && path[end]) {
        end++;
    }
    return end + 1 == count && call(NR_getcwd, 0, sizeof(path), 0, 0) == -EFAULT &&
           call(NR_getcwd, (long)path, 1, 0, 0) == -ERANGE;
}

static unsigned read_u16(const unsigned char* p) {
    return p[0] | (unsigned)p[1] << 8;
}

static unsigned read_u32(const unsigned char* p) {
    return read_u16(p) | read_u16(p + 2) << 16;
}

static int probe_stat(const char* executable) {
    enum { AT_FDCWD_VALUE = -100,
           SYMLINK_NOFOLLOW = 0x100 };
#if defined(__i386__)
    enum { stat_size = 96,
           mode_offset = 16,
           size_offset = 44 };
#elif defined(__x86_64__)
    enum { stat_size = 144,
           mode_offset = 24,
           size_offset = 48 };
#else
    enum { stat_size = 128,
           mode_offset = 16,
           size_offset = 48 };
#endif
    unsigned char record[257];
    /* The link, the opened file and both stat APIs must describe the same ELF. */
    const char self[] = "/proc/self/exe";
    enum { EMPTY_PATH = 0x1000 };
#if defined(__aarch64__)
    enum { nofollow = 0100000 };
#else
    enum { nofollow = 0400000 };
#endif
    long fd = call(NR_openat, AT_FDCWD_VALUE, (long)self, 0, 0);
    if (fd < 0 || call(NR_fstatat, AT_FDCWD_VALUE, (long)executable, (long)record, 0)) {
        return 0;
    }
    unsigned expected = read_u32(record + size_offset);
    if (!expected || call(NR_fstat, fd, (long)record, 0, 0) ||
        read_u32(record + size_offset) != expected ||
        call(NR_fstatat, AT_FDCWD_VALUE, (long)self, (long)record, 0) ||
        read_u32(record + size_offset) != expected ||
        call5(NR_statx, AT_FDCWD_VALUE, (long)self, 0, 0x200, (long)record) ||
        read_u32(record + 40) != expected ||
        call5(NR_statx, fd, (long)"", EMPTY_PATH, 0x200, (long)record) ||
        read_u32(record + 40) != expected ||
        call(NR_fstatat, AT_FDCWD_VALUE, (long)self, (long)record, SYMLINK_NOFOLLOW) ||
        (read_u32(record + mode_offset) & 0170000) != 0120000 ||
        call(NR_openat, AT_FDCWD_VALUE, (long)self, nofollow, 0) != -40 /* ELOOP */ ||
        call(NR_close, fd, 0, 0, 0)) {
        return 0;
    }
    record[stat_size] = 0x5a;
    if (call(NR_fstat, 1, (long)record, 0, 0) ||
        !(read_u32(record + mode_offset) & 0170000) || record[stat_size] != 0x5a ||
        call(NR_fstat, 1, 0, 0, 0) != -EFAULT) {
        return 0;
    }
#ifdef TEST_SYMLINK
    if (call(NR_fstatat, AT_FDCWD_VALUE, (long)TEST_SYMLINK, (long)record, SYMLINK_NOFOLLOW) ||
        (read_u32(record + mode_offset) & 0170000) != 0120000 ||
        read_u32(record + size_offset) != sizeof("aemu-link-target") - 1) {
        return 0;
    }
    record[256] = 0x5a;
    if (call5(NR_statx, AT_FDCWD_VALUE, (long)TEST_SYMLINK, SYMLINK_NOFOLLOW, 0x201,
              (long)record) ||
        (read_u16(record + 28) & 0170000) != 0120000 ||
        read_u32(record + 40) != sizeof("aemu-link-target") - 1 ||
        record[256] != 0x5a ||
        call5(NR_statx, AT_FDCWD_VALUE, (long)TEST_SYMLINK, SYMLINK_NOFOLLOW, 0x201, 0) != -EFAULT) {
        return 0;
    }
#endif
    return 1;
}

static int probe_descriptor_structures(void) {
#if defined(__i386__)
    enum { NR_pread = 180,
           NR_pwrite = 181,
           NR_fsync = 118,
           NR_fdatasync = 148,
           NR_fchmod = 94,
           NR_ioctl = 54,
           NR_fcntl = 55,
           NR_fcntl64 = 221,
           NR_pipe2 = 331,
           NR_getdents64 = 220,
           NR_writev = 146,
           NR_times = 43,
           NR_getrusage = 77,
           NR_sysinfo = 116,
           NR_lseek = 19,
           NR_ftruncate = 93 };
#elif defined(__x86_64__)
    enum { NR_pread = 17,
           NR_pwrite = 18,
           NR_fsync = 74,
           NR_fdatasync = 75,
           NR_fchmod = 91,
           NR_ioctl = 16,
           NR_fcntl = 72,
           NR_pipe2 = 293,
           NR_getdents64 = 217,
           NR_writev = 20,
           NR_times = 100,
           NR_getrusage = 98,
           NR_sysinfo = 99,
           NR_lseek = 8,
           NR_ftruncate = 77 };
#else
    enum { NR_pread = 67,
           NR_pwrite = 68,
           NR_fsync = 82,
           NR_fdatasync = 83,
           NR_fchmod = 52,
           NR_ioctl = 29,
           NR_fcntl = 25,
           NR_pipe2 = 59,
           NR_getdents64 = 61,
           NR_writev = 66,
           NR_times = 153,
           NR_getrusage = 165,
           NR_sysinfo = 179,
           NR_lseek = 62,
           NR_ftruncate = 46 };
#endif
    int pipes[2];
    if (call(NR_pipe2, 0, 0, 0, 0) != -EFAULT ||
        call(NR_pipe2, (long)pipes, 0, 0, 0)) {
        return 0;
    }
    const char text[] = "data";
    unsigned long vec[] = {(unsigned long)text, 2, (unsigned long)(text + 2), 2};
    unsigned long bad[] = {0, 0, 0, 1};
    unsigned long partial[] = {(unsigned long)text, 2, 0, 1, (unsigned long)text, 1};
    int available;
    if (call(NR_fcntl, 256, 1, 0, 0) != -EBADF ||
        call(NR_writev, pipes[1], (long)bad, 2, 0) != -EFAULT ||
        call(NR_writev, pipes[1], (long)partial, 3, 0) != 2 ||
        call(NR_writev, pipes[1], (long)vec, 2, 0) != 4 ||
        call(NR_writev, pipes[1], 0, 1, 0) != -EFAULT ||
        call(NR_ioctl, pipes[0], 0x541b, (long)&available, 0) ||
        available != 6 || call(NR_ioctl, pipes[0], 0x541b, 0, 0) != -EFAULT) {
        return 0;
    }
    call(NR_close, pipes[0], 0, 0, 0);
    call(NR_close, pipes[1], 0, 0, 0);

    unsigned long data[18];
    if (call(NR_times, (long)data, 0, 0, 0) < 0 ||
        call(NR_times, 1, 0, 0, 0) != -EFAULT ||
        call(NR_getrusage, 0, (long)data, 0, 0) ||
        call(NR_getrusage, 0, 0, 0, 0) != -EFAULT ||
        call(NR_sysinfo, (long)data, 0, 0, 0) ||
        call(NR_sysinfo, 0, 0, 0, 0) != -EFAULT) {
        return 0;
    }
#ifdef TEST_RENAME_TO
    int file = call(NR_openat, -100, (long)TEST_RENAME_TO, 2, 0);
    struct {
        unsigned short type, whence;
#ifndef __i386__
        unsigned pad;
#endif
        long start, length;
        int pid;
#ifndef __i386__
        unsigned reserved;
#endif
    } lock = {.type = 1};
    char byte;
    if (file < 0 || call(NR_pwrite, file, (long)"p", 1, 7) != 1 ||
        call(NR_pread, file, (long)&byte, 1, 7) != 1 || byte != 'p' ||
        call(NR_lseek, file, 0, 1, 0) != 0 || call(NR_fchmod, file, 0600, 0, 0) ||
        call(NR_fdatasync, file, 0, 0, 0) || call(NR_fsync, file, 0, 0, 0)) {
        return 0;
    }
#ifdef __i386__
    if (call5(NR_pread, file, (long)&byte, 1, 0, 1) != 0) {
        return 0;
    }
#elif defined(__x86_64__)
    /* int 0x80 uses i386 numbers and a split 64-bit offset. */
    static char compat;
    long result;
    __asm__ volatile("int $0x80" : "=a"(result)
                     : "0"(180), "b"(file), "c"(&compat), "d"(1), "S"(7), "D"(0)
                     : "memory", "cc");
    if (result != 1 || compat != 'p') {
        return 0;
    }
#endif
    if (call(NR_fcntl, file, 5, (long)&lock, 0) || lock.type != 2 ||
        call(NR_fcntl, file, 5, 0, 0) != -EFAULT ||
        call(NR_lseek, file, -1, 2, 0) != 11 ||
        call(NR_ftruncate, file, 12, 0, 0) ||
        call(NR_ftruncate, file, -1, 0, 0) != -EINVAL) {
        return 0;
    }
#ifdef __i386__
    struct __attribute__((packed)) {
        unsigned short type, whence;
        long long start, length;
        int pid;
    } wide_lock = {.type = 1};
    if (call(NR_fcntl64, file, 12, (long)&wide_lock, 0) || wide_lock.type != 2) {
        return 0;
    }
#endif
    if (call(NR_close, file, 0, 0, 0)) {
        return 0;
    }
#endif
#ifdef TEST_DIRECTORY
#ifdef __aarch64__
    const int directory_flag = 040000;
#else
    const int directory_flag = 0200000;
#endif
    /* Only the first page is writable. getdents64 may return complete
     * entries there even when the requested capacity spans another page. */
    long entries = call6(NR_mmap, 0, 8192, 3, 0x22, -1, 0);
    if ((unsigned long)entries >= (unsigned long)-4095 ||
        call(NR_mprotect, entries + 4096, 4096, 0, 0)) {
        return 0;
    }
    int dir = call(NR_openat, -100, (long)TEST_DIRECTORY, directory_flag, 0);
    if (dir < 0 || !(call(NR_fcntl, dir, 3, 0, 0) & directory_flag) ||
        call(NR_getdents64, dir, 0, sizeof(data), 0) != -EFAULT ||
        call(NR_getdents64, dir, entries, 8192, 0) <= 0 ||
        call(NR_munmap, entries, 8192, 0, 0)) {
        return 0;
    }
    call(NR_close, dir, 0, 0, 0);
#endif
    return 1;
}

static unsigned long long counter_ns(void) {
#if defined(__i386__) || defined(__x86_64__)
    unsigned lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)::"memory");
    return ((unsigned long long)hi << 32) | lo;
#else
    unsigned long value;
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(value)::"memory");
    return value * 1000;
#elif defined(__riscv)
    __asm__ volatile("rdtime %0" : "=r"(value)::"memory");
    return value;
#else
    __asm__ volatile("rdtime.d %0, $zero" : "=r"(value)::"memory");
    return value * 10;
#endif
#endif
}

static int probe_time(void) {
    enum { CLOCK_MONOTONIC = 1 };
    long time[2];
    unsigned long long before = counter_ns();
    long result = call(NR_clock_gettime, CLOCK_MONOTONIC, (long)time, 0, 0);
    unsigned long long after = counter_ns();
    if (result ||
        time[1] < 0 || time[1] >= 1000000000 ||
        call(NR_clock_gettime, CLOCK_MONOTONIC, 0, 0, 0) != -EFAULT ||
        call(NR_clock_gettime, 0x7fffffff, (long)time, 0, 0) != -EINVAL) {
        return 0;
    }
    unsigned long long ns = (unsigned long long)time[0] * 1000000000 + time[1];
    if (ns < before || ns > after + 999) {
        return 0;
    }
#if defined(__i386__)
    long long time64[2];
    if (call(NR_clock_gettime64, CLOCK_MONOTONIC, (long)time64, 0, 0) ||
        time64[1] < 0 || time64[1] >= 1000000000) {
        return 0;
    }
#endif
#if defined(__riscv) || defined(__loongarch__)
    int zone[2];
    if (call(NR_gettimeofday, (long)time, (long)zone, 0, 0) ||
        time[1] < 0 || time[1] >= 1000000 ||
        call(NR_gettimeofday, 0, (long)zone, 0, 0) ||
        call(NR_gettimeofday, 0, 1, 0, 0) != -EFAULT) {
        return 0;
    }
#endif
    return 1;
}

static int probe_scalar_accesses(char* same_page, char* cross_page) {
    unsigned long data = (unsigned long)0x9182736455463728ULL;
    unsigned long same, cross;
#if defined(__i386__) || defined(__x86_64__)
#define STORE(addr) "mov %4, (" addr ")\n"
#define LOAD(dst, addr) "mov (" addr "), " dst "\n"
#elif defined(__aarch64__)
#define STORE(addr) "str %4, [" addr "]\n"
#define LOAD(dst, addr) "ldr " dst ", [" addr "]\n"
#elif defined(__riscv)
#define STORE(addr) "sd %4, 0(" addr ")\n"
#define LOAD(dst, addr) "ld " dst ", 0(" addr ")\n"
#else
#define STORE(addr) "st.d %4, " addr ", 0\n"
#define LOAD(dst, addr) "ld.d " dst ", " addr ", 0\n"
#endif
    __asm__ volatile(STORE("%2") STORE("%3") LOAD("%0", "%2") LOAD("%1", "%3")
                     : "=&r"(same), "=&r"(cross)
                     : "r"(same_page), "r"(cross_page), "r"(data) : "memory");
#undef LOAD
#undef STORE
    return same == data && cross == data;
}

extern void _start(void);
#if defined(__i386__)
__asm__(".text\n.global _start\n_start:\nmov %esp,%eax\nsub $12,%esp\npush %eax\ncall probe");
#elif defined(__x86_64__)
__asm__(".text\n.global _start\n_start:\nmov %rsp,%rdi\ncall probe");
#elif defined(__aarch64__)
__asm__(".text\n.global _start\n_start:\nmov x0,sp\nb probe");
#elif defined(__riscv)
__asm__(".text\n.global _start\n_start:\nmv a0,sp\nj probe");
#elif defined(__loongarch__)
__asm__(".text\n.global _start\n_start:\nmove $a0,$sp\nb probe");
#endif

static const unsigned long* initial_auxv(const unsigned long* stack) {
    stack += stack[0] + 2;
    while (*stack++) {
    }
    return stack;
}

/* Report the kernel ABI and architectural identity as observed by guest code.
 * Keep this probe independent of AEMU's host feature tables. */
static int dump_caps(const unsigned long* stack) {
    unsigned long caps[2] = {0};
    for (const unsigned long* p = initial_auxv(stack); *p; p += 2) {
        if (*p == 16 || *p == 26) {
            caps[*p == 26] = p[1]; /* AT_HWCAP, AT_HWCAP2 */
        }
    }
    if (call(NR_write, 1, (long)caps, sizeof(caps), 0) != sizeof(caps)) {
        return 1;
    }
#if defined(__i386__) || defined(__x86_64__)
    static const unsigned leaves[][2] = {
        {0},
        {1},
        {7},
        {7, 1},
        {0xd, 1},
        {0x1e, 1},
        {0x24},
        {0x24, 1},
        {0x80000001},
    };
    unsigned regs[sizeof(leaves) / sizeof(leaves[0])][4];
    for (unsigned i = 0; i < sizeof(leaves) / sizeof(leaves[0]); i++) {
        __asm__ volatile("cpuid" : "=a"(regs[i][0]), "=b"(regs[i][1]),
                                   "=c"(regs[i][2]), "=d"(regs[i][3]) : "a"(leaves[i][0]), "c"(leaves[i][1]));
    }
#elif defined(__aarch64__)
    unsigned lane;
    __asm__ volatile("movi v0.16b, #42; umov %w0, v0.b[0]" : "=r"(lane)::"v0");
    if (lane != 42) {
        return 1;
    }
    unsigned long regs[4];
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(regs[0]));
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(regs[1]));
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(regs[2]));
    __asm__ volatile("mrs %0, S3_0_C0_C4_5" : "=r"(regs[3])); /* ID_AA64SMFR0_EL1 */
#elif defined(__riscv)
    unsigned long regs[] = {4, 0}; /* RISCV_HWPROBE_KEY_IMA_EXT_0 */
    if (call5(258, (long)regs, 1, 0, 0, 0) || regs[0] != 4) {
        return 1;
    }
#elif defined(__loongarch__)
    unsigned long regs[2];
    __asm__ volatile("cpucfg %0, $zero" : "=r"(regs[0]));
    __asm__ volatile("cpucfg %0, %1" : "=r"(regs[1]) : "r"(2UL));
#endif
    return call(NR_write, 1, (long)regs, sizeof(regs), 0) != sizeof(regs);
}

/* Exercise the same encoding with its extension enabled and disabled. */
static void optional_insn(void) {
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("aesenc %xmm0, %xmm0");
#elif defined(__aarch64__)
    __asm__ volatile(".inst 0x0420e3e0" ::: "x0"); /* cntb x0 */
#elif defined(__riscv)
    __asm__ volatile(".4byte 0x0aa52533" ::: "a0"); /* clmulr needs Zbc even with Zbkc. */
#elif defined(__loongarch__)
    __asm__ volatile(".word 0x71270000"); /* vxor.v vr0,vr0,vr0 */
#endif
}

static int probe_initial_stack(const unsigned long* stack) {
    static const unsigned char old_random[16] = {
        0x77,
        0x66,
        0x55,
        0x44,
        0x33,
        0x22,
        0x11,
        0,
        0xff,
        0xee,
        0xdd,
        0xcc,
        0xbb,
        0xaa,
        0x99,
        0x88,
    };
    if (((unsigned long)stack & 15) || !stack[0] || !stack[1]) {
        return 0;
    }
    stack = initial_auxv(stack);
    unsigned found = 0;
    for (; *stack; stack += 2) {
        if (stack[0] == 9 && stack[1] == (unsigned long)_start) {
            found |= 1;
        }
        if (stack[0] == 17 && stack[1] == 100) {
            found |= 2;
        }
        if (stack[0] == 16 && stack[1]) {
            found |= 8;
        }
        if (stack[0] == 25 && stack[1]) {
            const unsigned char* random = (void*)stack[1];
            unsigned different = 0;
            for (unsigned i = 0; i < sizeof(old_random); i++) {
                different |= old_random[i] ^ random[i];
            }
            if (different) {
                found |= 4;
            }
        }
    }
    return found == 15;
}

static int probe_brk(void) {
    long start = call(NR_brk, 0, 0, 0, 0);
    long end = start + 4096;
    if (start <= 0 || call(NR_brk, end, 0, 0, 0) != end) {
        return 0;
    }
    volatile unsigned char* heap = (void*)start;
    heap[0] = 0x5a;
    return call(NR_brk, start, 0, 0, 0) == start &&
           call(NR_brk, end, 0, 0, 0) == end && heap[0] == 0;
}

#if defined(__i386__) || defined(__x86_64__)
__attribute__((target("sse2,mmx"))) static int probe_x86_fp(void) {
    static unsigned char state[512] __attribute__((aligned(16)));
    const unsigned long long value = 0x3ff8000000000000ULL; /* 1.5 */
    const unsigned short x87_round_down = 0x077f;
    const unsigned sse_round_up = 0x5f80, sse_default = 0x1f80;
    int rounded_down, rounded_up;

    __asm__ volatile("fninit; fldcw %1; fldl %2; fistpl %0; fninit"
                     : "=m"(rounded_down) : "m"(x87_round_down), "m"(value) : "st");
    __asm__ volatile("ldmxcsr %2; movsd %3, %%xmm0; fxsave %1; "
                     "pxor %%xmm0, %%xmm0; fxrstor %1; cvtsd2si %%xmm0, %0; ldmxcsr %4"
                     : "=r"(rounded_up), "+m"(state)
                     : "m"(sse_round_up), "m"(value), "m"(sse_default)
                     : "xmm0", "memory");
    __asm__ volatile("pxor %%mm0, %%mm0; emms; clflush %0" ::"m"(state[0]) : "mm0", "memory");
    return rounded_down == 1 && rounded_up == 2;
}
#endif

#ifdef __loongarch__
static int probe_mul_wrap(void) {
    unsigned long doubleword, word;
    unsigned long min = 0x8000000000000000UL;
    unsigned long word_input = 0x40000000UL;
    __asm__ volatile("mul.d %0, %2, %3\n\tmul.w %1, %4, %3"
                     : "=&r"(doubleword), "=r"(word)
                     : "r"(min), "r"(2UL), "r"(word_input));
    return doubleword == 0 && word == 0xffffffff80000000UL;
}
#endif

void probe(const unsigned long* stack) {
#ifdef __riscv
    if (stack[0] == 2 && ((const char*)stack[2])[0] == ':') {
        unsigned long cycle, retired, cycle_end, retired_end;
        __asm__ volatile("rdcycle %0\n\trdinstret %1\n\trdcycle %2\n\trdinstret %3"
                         : "=r"(cycle), "=r"(retired), "=r"(cycle_end), "=r"(retired_end));
        unsigned long counts[] = {cycle_end - cycle, retired_end - retired};
        call(NR_exit, call(NR_write, 1, (long)counts, sizeof(counts), 0) != sizeof(counts), 0, 0, 0);
        __builtin_unreachable();
    }
#endif
    if (stack[0] == 2 && ((const char*)stack[2])[0] == '^') {
        long ts[2];
        if (call(NR_clock_gettime, 1, (long)ts, 0, 0) ||
            call(NR_write, 1, (long)ts, sizeof(ts), 0) != sizeof(ts)) {
            call(NR_exit, 1, 0, 0, 0);
        }
        call(NR_exit, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    if (stack[0] == 2 && ((const char*)stack[2])[0] == '@') {
        if (((const char*)stack[2])[1]) {
            optional_insn();
        }
        call(NR_exit, dump_caps(stack), 0, 0, 0);
        __builtin_unreachable();
    }
#ifdef __x86_64__
    if (stack[0] == 2 && ((const char*)stack[2])[0] == '&') {
        call_i386(1, 37, 0, 0, 0, 0, 0);
        call(NR_exit, 42, 0, 0, 0);
        __builtin_unreachable();
    }
#endif
    if (stack[0] == 2 && ((const char*)stack[2])[0] == '!') {
#ifdef __loongarch__
        __asm__ volatile("ibar 64; ibar 65" ::: "memory");
#endif
        call(NR_exit, 37, 0, 0, 0);
        __builtin_unreachable();
    }
    if (stack[0] == 2 && ((const char*)stack[2])[0] == '%') {
        int execute = ((const char*)stack[2])[1] == 'x';
        call(NR_exit, !probe_mappings(execute), 0, 0, 0);
        __builtin_unreachable();
    }
    if (stack[0] == 2 && ((const char*)stack[2])[0] == '?') {
#if defined(__i386__) || defined(__x86_64__)
        __asm__ volatile("ud2");
#elif defined(__aarch64__)
        __asm__ volatile(".word 0");
#else
        __asm__ volatile(".word 0xffffffff");
#endif
        __builtin_unreachable();
    }
    if (stack[0] == 2 && ((const char*)stack[2])[0] == '~') {
        call(NR_exit, !probe_signal_context(), 0, 0, 0);
        __builtin_unreachable();
    }
    enum { RLIMIT_NOFILE = 7 };
    static struct {
        char sysname[65], node[65], release[65], version[65], machine[65], domain[65];
    } u;
    static char pathname[8192] __attribute__((aligned(4096)));
    char* name = pathname + 4093;
#if defined(__i386__) || defined(__x86_64__)
    if (!probe_x86_fp()) {
        call(NR_exit, 1, 0, 0, 0);
        __builtin_unreachable();
    }
#endif
#ifdef __i386__
    if (!probe_ldt()) {
        call(NR_exit, 1, 0, 0, 0);
        __builtin_unreachable();
    }
#endif
    if (!probe_signal_context()) {
        call(NR_exit, 1, 0, 0, 0);
        __builtin_unreachable();
    }
#ifdef __x86_64__
    if (!probe_compat_syscalls()) {
        call(NR_exit, 1, 0, 0, 0);
        __builtin_unreachable();
    }
#endif
    if (!probe_scalar_accesses(pathname + 1, name)) {
        call(NR_exit, 1, 0, 0, 0);
        __builtin_unreachable();
    }
    char target[16];
    unsigned long long limits[2] = {0};
    const char proc_exe[] = "/proc/self/exe";
    for (unsigned i = 0; i < sizeof(proc_exe); i++) {
        name[i] = proc_exe[i];
    }
    int tid = call(NR_set_tid_address, 0, 0, 0, 0);
    int status = 1;
#ifdef TEST_RENAME_FROM
    if (call(NR_renameat2, -100, (long)TEST_RENAME_FROM, -100, (long)TEST_RENAME_TO)) {
        call(NR_exit, status, 0, 0, 0);
        __builtin_unreachable();
    }
#endif
#ifdef TEST_SYMLINK
    target[2] = 'x';
    if (call(NR_readlinkat, -100, (long)TEST_SYMLINK, (long)target, 2) != 2 ||
        target[0] != 'a' || target[1] != 'e' || target[2] != 'x') {
        call(NR_exit, status, 0, 0, 0);
        __builtin_unreachable();
    }
#endif
    if (!probe_descriptor_structures()) {
        call(NR_exit, status, 0, 0, 0);
        __builtin_unreachable();
    }
#ifdef __loongarch__
    if (!probe_mul_wrap()) {
        call(NR_exit, status, 0, 0, 0);
        __builtin_unreachable();
    }
#endif
    if (tid > 0 && call(NR_getpid, 0, 0, 0, 0) == tid &&
        probe_initial_stack(stack) && probe_brk() && probe_getcwd() && probe_time() &&
        probe_stat((const char*)stack[1]) &&
        call(NR_uname, (long)&u, 0, 0, 0) == 0 &&
        call(NR_uname, 0, 0, 0, 0) == -EFAULT &&
        call(NR_readlinkat, -100, (long)name, (long)target, sizeof(target)) > 0 &&
        target[0] == '/' &&
        call(NR_readlinkat, -100, (long)name, 0, sizeof(target)) == -EFAULT &&
        call(NR_prlimit64, 0, RLIMIT_NOFILE, 0, (long)limits) == 0 &&
        limits[0] > 0 && limits[0] <= limits[1]) {
        if (call(NR_write, 1, (long)&tid, sizeof(tid), 0) == sizeof(tid) &&
            call(NR_write, 1, (long)u.machine, sizeof(u.machine), 0) == sizeof(u.machine)) {
            status = 0;
        }
    }
    call(NR_exit, status, 0, 0, 0);
    __builtin_unreachable();
}
