/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise precise vector load restart through the Linux signal ABI. */
#include <stdint.h>

enum { PAGE_SIZE = 4096,
       SIGSEGV = 11,
       SEGV_ACCERR = 2,
       RVV_MAGIC = 0x53465457 };

typedef struct VectorContext {
    uint64_t vstart, vl, vtype, vcsr, vlenb;
    uintptr_t datap;
} VectorContext;

static uint32_t pages[2 * PAGE_SIZE / sizeof(uint32_t)] __attribute__((aligned(PAGE_SIZE)));
static uint32_t* const guard = pages + PAGE_SIZE / sizeof(uint32_t);
static volatile unsigned phase, signals;

static long syscall4(long nr, long a0, long a1, long a2, long a3) {
    register long number __asm__("a7") = nr;
    register long r0 __asm__("a0") = a0, r1 __asm__("a1") = a1;
    register long r2 __asm__("a2") = a2, r3 __asm__("a3") = a3;

    __asm__ volatile("ecall" : "+r"(r0) : "r"(number), "r"(r1), "r"(r2), "r"(r3) : "memory");
    return r0;
}

static _Noreturn void finish(int status) {
    syscall4(93, status, 0, 0, 0);
    __builtin_unreachable();
}

static void protect_guard(long prot) {
    if (syscall4(226, (uintptr_t)guard, PAGE_SIZE, prot, 0)) {
        finish(2);
    }
}

static void handle_fault(int sig, const uint8_t* info, const uint8_t* context) {
    uint64_t start, vl;
    uint32_t low, next, other;
    const uint32_t* header = (const void*)(context + 952);

    if (sig != SIGSEGV || *(const uint32_t*)(info + 8) != SEGV_ACCERR ||
        *(const uintptr_t*)(info + 16) != (uintptr_t)guard || signals != phase) {
        finish(3);
    }
    if (header[0] == RVV_MAGIC) {
        const VectorContext* state = (const void*)(header + 2);
        const uint32_t* v8 = (const void*)(state->datap + 8 * state->vlenb);
        const uint32_t* v9 = (const void*)(state->datap + 9 * state->vlenb);
        start = state->vstart;
        vl = state->vl;
        low = v8[0];
        next = v8[1];
        other = v9[0];
    } else {
        /* QEMU Linux-user leaves live RVV state in place without an RVV frame. */
        uint64_t vlenb;
        __asm__ volatile("csrr %0, vlenb" : "=r"(vlenb));
        uint32_t v8[vlenb / 4], v9[vlenb / 4];
        __asm__ volatile("csrrw %0, vstart, zero; csrr %1, vl;"
                         "vs1r.v v8, (%2); vs1r.v v9, (%3); csrw vstart, %0"
                         : "=&r"(start), "=&r"(vl) : "r"(v8), "r"(v9) : "memory");
        low = v8[0];
        next = v8[1];
        other = v9[0];
    }

    if (phase == 0) {
        if (start || vl != 2 || low != 5 || other != 6) {
            finish(4);
        }
    } else if (start != 2 || vl != 4 || low != 100 || next != 101) {
        finish(5);
    }

    protect_guard(3);
    guard[-2] = 200;
    guard[-1] = 201;
    guard[0] = 202;
    guard[1] = 203;
    ++signals;
}

void _start(void) {
    const uintptr_t action[] = {(uintptr_t)handle_fault, 4, 0};
    uint32_t result[4];
    uint64_t start, vl;

    if (syscall4(134, SIGSEGV, (uintptr_t)action, 0, 8)) {
        finish(1);
    }

    /* Only field zero of segment zero is readable. Neither field is written
     * to the destination before this fault, and the original VL survives. */
    guard[-1] = 101;
    guard[2] = 204;
    protect_guard(0);
    __asm__ volatile("vsetivli zero, 2, e32, m1, tu, mu; vmv.v.i v8, 5; vmv.v.i v9, 6;"
                     "vlseg2e32ff.v v8, (%3); csrr %0, vstart; csrr %1, vl; vsseg2e32.v v8, (%2)"
                     : "=&r"(start), "=&r"(vl) : "r"(result), "r"(guard - 1)
                     : "v8", "v9", "memory");
    if (signals != 1 || start || vl != 2 || result[0] != 201 || result[1] != 202 ||
        result[2] != 203 || result[3] != 204) {
        finish(6);
    }

    /* A regular vector load restarts at element two. The handler overwrites
     * both earlier input elements so a restart at zero is detectable. */
    phase = 1;
    guard[-2] = 100;
    guard[-1] = 101;
    protect_guard(0);
    __asm__ volatile("vsetivli zero, 4, e32, m1, tu, mu; vle32.v v8, (%2);"
                     "csrr %0, vstart; vse32.v v8, (%1)"
                     : "=&r"(start) : "r"(result), "r"(guard - 2) : "v8", "memory");
    if (signals != 2 || start || result[0] != 100 || result[1] != 101 ||
        result[2] != 202 || result[3] != 203) {
        finish(7);
    }

    /* A fault in the second segment truncates VL without touching that
     * segment's registers, including when vstart already points there. */
    guard[-3] = 10;
    guard[-2] = 11;
    guard[-1] = 12;
    protect_guard(0);
    for (unsigned initial = 0; initial < 2; ++initial) {
        __asm__ volatile("vsetivli zero, 2, e32, m1, tu, mu; vmv.v.i v8, 5; vmv.v.i v9, 6;"
                         "csrw vstart, %4; vlseg2e32ff.v v8, (%3); csrr %0, vstart; csrr %1, vl;"
                         "vsetivli zero, 2, e32, m1, tu, mu; vsseg2e32.v v8, (%2)"
                         : "=&r"(start), "=&r"(vl) : "r"(result), "r"(guard - 3), "r"(initial)
                         : "v8", "v9", "memory");
        if (signals != 2 || start || vl != 1 || result[0] != (initial ? 5 : 10) ||
            result[1] != (initial ? 6 : 11) || result[2] != 5 || result[3] != 6) {
            finish(8);
        }
    }
    finish(0);
}
