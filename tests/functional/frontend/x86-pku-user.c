/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>

#define PAGE 4096
#define PKRU_STATE (UINT64_C(1) << 9)
#define PKRU_AD 1U
#define PKRU_WD 2U
#define SA_RESTORER 0x04000000

static uint32_t xsave_pkru_offset, interrupted_pkru;
static volatile unsigned fault_count;
static unsigned fault_key, fault_error;
static uintptr_t fault_address;

long probe_read(const void* address);
long probe_write(void* address);
void fault_resume(void);
void signal_return(void);

asm("probe_read:\n\t"
    "movzbl (%rdi), %eax\n\t"
    "xor %eax, %eax\n\t"
    "ret\n"
    "probe_write:\n\t"
    "movb $0xc3, (%rdi)\n\t"
    "xor %eax, %eax\n\t"
    "ret\n"
    "fault_resume:\n\t"
    "mov $1, %eax\n\t"
    "ret\n"
    "signal_return:\n\t"
    "mov $15, %eax\n\t"
    "syscall\n\t"
    "ud2\n");

static long syscall6(long nr, long a, long b, long c, long d, long e, long f) {
    register long arg4 asm("r10") = d;
    register long arg5 asm("r8") = e;
    register long arg6 asm("r9") = f;
    long result;
    asm volatile("syscall" : "=a"(result) : "a"(nr), "D"(a), "S"(b), "d"(c),
                                            "r"(arg4), "r"(arg5), "r"(arg6) : "rcx", "r11", "memory");
    return result;
}

static _Noreturn void finish(int status) {
    syscall6(SYS_exit, status, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static uint32_t read_pkru(void) {
    uint32_t eax, edx;
    asm volatile("rdpkru" : "=a"(eax), "=d"(edx) : "c"(0) : "memory");
    return eax;
}

static void write_pkru(uint32_t rights) {
    asm volatile("wrpkru" : : "a"(rights), "c"(0), "d"(0) : "memory");
}

static void signal_handler(int number, siginfo_t* info, void* context) {
    ucontext_t* uc = context;
    greg_t* gregs = uc->uc_mcontext.gregs;
    const char* fp = (const char*)uc->uc_mcontext.fpregs;
    if (number != SIGSEGV || info->si_code != SEGV_PKUERR ||
        info->si_pkey != fault_key || (uintptr_t)info->si_addr != fault_address ||
        gregs[REG_TRAPNO] != 14 || (gregs[REG_ERR] & 0x27) != fault_error) {
        finish(24);
    }
    if (!fp || !(*(const uint64_t*)(fp + 512) & PKRU_STATE) ||
        *(const uint32_t*)(fp + xsave_pkru_offset) != interrupted_pkru ||
        read_pkru() != 0x55555554) {
        finish(25);
    }
    fault_count++;
    gregs[REG_RIP] = (uintptr_t)fault_resume;
}

static void expect_fault(unsigned key, void* address, unsigned error) {
    fault_key = key;
    fault_error = error;
    fault_address = (uintptr_t)address;
    interrupted_pkru = read_pkru();
    unsigned before = fault_count;
    long result = error & 2 ? probe_write(address) : probe_read(address);
    if (result != 1 || fault_count != before + 1 || read_pkru() != interrupted_pkru) {
        finish(26);
    }
}

static long map(unsigned size) {
    return syscall6(SYS_mmap, 0, size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

_Noreturn void _start(void) {
    uint32_t eax = 7, ebx, ecx = 0, edx;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if ((ecx & 0x18) != 0x18) {
        finish(1);
    }
    eax = 0xd;
    ecx = 9;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (eax != 8 || ebx < 576) {
        finish(2);
    }
    xsave_pkru_offset = ebx;
    struct {
        void (*handler)(int, siginfo_t*, void*);
        unsigned long flags;
        void (*restorer)(void);
        uint64_t mask;
    } action = {signal_handler, SA_SIGINFO | SA_RESTORER, signal_return, 0};
    if (syscall6(SYS_rt_sigaction, SIGSEGV, (long)&action, 0, 8, 0, 0)) {
        finish(3);
    }
    long address = map(2 * PAGE);
    long key = syscall6(SYS_pkey_alloc, 0, PKRU_WD, 0, 0, 0, 0);
    if (address < 0 || key <= 0 || key > 15) {
        finish(4);
    }
    unsigned shift = 2 * key;
    if (((read_pkru() >> shift) & 3) != PKRU_WD ||
        probe_write((void*)address) || probe_write((void*)(address + PAGE)) ||
        syscall6(SYS_pkey_mprotect, address, PAGE, PROT_READ | PROT_WRITE, key, 0, 0) ||
        probe_read((void*)address)) {
        finish(5);
    }
    expect_fault(key, (void*)address, 0x27);
    if (syscall6(SYS_mprotect, address, PAGE, PROT_READ, 0, 0, 0)) {
        finish(14);
    }
    expect_fault(key, (void*)address, 0x27);
    write_pkru(0);
    if (syscall6(SYS_mprotect, address, PAGE, PROT_READ | PROT_WRITE, 0, 0, 0) ||
        probe_write((void*)address) || probe_read((void*)address)) {
        finish(6);
    }
    write_pkru(PKRU_AD << shift);
    expect_fault(key, (void*)address, 0x25);
    if (probe_write((void*)(address + PAGE))) {
        finish(7);
    }
    long moved = map(PAGE);
    if (moved < 0 || syscall6(SYS_mremap, address, PAGE, PAGE, MREMAP_FIXED | MREMAP_MAYMOVE,
                              moved, 0) != moved) {
        finish(8);
    }
    expect_fault(key, (void*)moved, 0x25);
    if (syscall6(SYS_pkey_free, key, 0, 0, 0, 0, 0) ||
        syscall6(SYS_pkey_mprotect, moved, PAGE, PROT_READ, key, 0, 0) != -22) {
        finish(9);
    }
    expect_fault(key, (void*)moved, 0x25);
    write_pkru(0);
    long code = address + PAGE;
    if (syscall6(SYS_mprotect, code, PAGE, PROT_EXEC, 0, 0, 0)) {
        finish(10);
    }
    uint32_t rights = read_pkru();
    if (!(rights & 0x55555554)) {
        finish(11);
    }
    ((void (*)(void))code)();
    expect_fault(__builtin_ctz(rights & 0x55555554) / 2, (void*)code, 0x25);
    write_pkru(0);
    if (probe_read((void*)code) ||
        syscall6(SYS_mprotect, code, PAGE, PROT_READ | PROT_EXEC, 0, 0, 0)) {
        finish(12);
    }
    write_pkru(rights);
    if (probe_read((void*)code)) {
        finish(13);
    }
    finish(0);
}
