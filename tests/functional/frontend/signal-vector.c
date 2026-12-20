/* Exercise signal frames with live vector state and guest edits to the payload. */
enum { SIGILL = 4,
       RT_SIGACTION = 134,
       SIGALTSTACK = 132,
       EXIT = 93 };
typedef unsigned long word;
static char stack[131072] __attribute__((aligned(16)));
static unsigned char saved[256] __attribute__((aligned(16)));
static volatile int handled;

static long syscall4(long nr, word a, word b, word c, word d) {
#ifdef __aarch64__
    register long n __asm__("x8") = nr;
    register word r0 __asm__("x0") = a, r1 __asm__("x1") = b;
    register word r2 __asm__("x2") = c, r3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(n), "r"(r1), "r"(r2), "r"(r3) : "memory");
#else
    register long n __asm__("a7") = nr;
    register word r0 __asm__("a0") = a, r1 __asm__("a1") = b;
    register word r2 __asm__("a2") = c, r3 __asm__("a3") = d;
#ifdef __riscv
    __asm__ volatile("ecall" : "+r"(r0) : "r"(n), "r"(r1), "r"(r2), "r"(r3) : "memory");
#else
    __asm__ volatile("syscall 0" : "+r"(r0) : "r"(n), "r"(r1), "r"(r2), "r"(r3) : "memory");
#endif
#endif
    return r0;
}

#ifdef __aarch64__
static unsigned char* find_record(unsigned char* data, unsigned magic) {
    for (;;) {
        unsigned* header = (void*)data;
        if (!header[0]) {
            return 0;
        }
        if (header[0] == magic) {
            return data;
        }
        if (header[0] == 0x45585401) {
            data = (void*)((word*)data)[1];
        } else {
            data += header[1];
        }
    }
}
#endif

#ifdef SIGNAL_LSX
enum { LOONG_CONTEXT = 0x53580001,
       LOONG_LAST_BYTE = 15 };
#else
enum { LOONG_CONTEXT = 0x41535801,
       LOONG_LAST_BYTE = 31 };
#endif

static void handler(int sig, void* info, unsigned char* context) {
    word* mc = (void*)(context + 176);
#ifdef __aarch64__
    unsigned char* sve = find_record(context + 464, 0x53564501);
    unsigned char* za = find_record(context + 464, 0x54366345);
    unsigned char* zt = find_record(context + 464, 0x5a544e01);
    mc[33] += 4;
    if (sve && ((unsigned*)sve)[1] > 272 && !(((unsigned*)sve)[2] >> 16) &&
        sve[16 + 255] == 9) {
        sve[16 + 255] = 42;
        handled = sig == SIGILL;
    } else if (sve && za && zt && ((unsigned*)sve)[1] > 272 && ((unsigned*)za)[1] > 272 &&
               sve[16 + 255] == 9 && za[16 + 255] == 9 && zt[16 + 63] == 11) {
        sve[16 + 255] = 42;
        za[16 + 255] = 43;
        zt[16 + 63] = 44;
        handled = sig == SIGILL;
    }
    __asm__ volatile("movi v0.16b, #0" ::: "v0");
#elif defined(__riscv)
    const unsigned* record = (void*)(context + 952);
    const word* state = (const void*)(record + 2);
    word vlenb;
    __asm__ volatile("csrr %0, vlenb" : "=r"(vlenb));
    mc[0] += 4;
    if (record[0] == 0x53465457 && state[1] == vlenb && state[4] == vlenb) {
        unsigned char* v8 = (void*)(state[5] + 8 * vlenb);
        if (v8[vlenb - 1] == 9) {
            v8[vlenb - 1] = 42;
            handled = sig == SIGILL;
        }
    }
    __asm__ volatile("vsetvli %0, zero, e8, m1, ta, ma; vmv.v.i v8, 0" : "=r"(vlenb)::"v8");
#else
    const unsigned* record = (void*)(context + 448);
    mc[0] += 4;
    if (record[0] == LOONG_CONTEXT) {
        unsigned char* xr0 = (void*)(record + 4);
        if (xr0[LOONG_LAST_BYTE] == 9) {
            xr0[LOONG_LAST_BYTE] = 42;
            handled = sig == SIGILL;
        }
    }
#ifdef SIGNAL_LSX
    __asm__ volatile("vrepli.b $vr0, 0");
#else
    __asm__ volatile("xvrepli.b $xr0, 0");
#endif
#endif
}

void _start(void) {
    word alt[3] = {(word)stack, 0, sizeof(stack)};
    const word action[] = {
        (word)handler,
        0x08000004,
        0,
#ifdef __aarch64__
        0,
#endif
    };
    if (syscall4(SIGALTSTACK, (word)alt, 0, 0, 0) ||
        syscall4(RT_SIGACTION, SIGILL, (word)action, 0, 8)) {
        syscall4(EXIT, 1, 0, 0, 0);
    }
#ifdef __aarch64__
    static const unsigned char zt_input[64] = {[63] = 11};
    unsigned z, za;
    if (syscall4(167, 50, 256, 0, 0) != 256) { /* PR_SVE_SET_VL */
        syscall4(EXIT, 2, 0, 0, 0);
    }
    __asm__ volatile("ptrue p0.b; mov z0.b, #9; .inst 0; lastb %w0, p0, z0.b"
                     : "=r"(z)::"v0", "memory");
    if (!handled || z != 42) {
        syscall4(EXIT, 1, 0, 0, 0);
    }
    handled = 0;
    if (syscall4(167, 63, 256, 0, 0) != 256) { /* PR_SME_SET_VL */
        syscall4(EXIT, 2, 0, 0, 0);
    }
    __asm__ volatile(
        ".inst 0xd503477f;" /* smstart */
        "ptrue p0.b; mov z0.b, #9; mov w12, #0;"
        ".inst 0xc0000000;" /* mova za0h.b[w12, 0], p0/m, z0.b */
        "mov x10, %2;"
        ".inst 0xe11f8140;" /* ldr zt0, [x10] */
        ".inst 0; lastb %w0, p0, z0.b;"
        ".inst 0xc0020001;" /* mova z1.b, p0/m, za0h.b[w12, 0] */
        "lastb %w1, p0, z1.b; mov x11, %3;"
        ".inst 0xe13f8160;" /* str zt0, [x11] */
        ".inst 0xd503467f"  /* smstop */
        : "=&r"(z), "=&r"(za) : "r"(zt_input), "r"(saved)
        : "x10", "x11", "x12", "v0", "v1", "memory");
    int correct = z == 42 && za == 43 && saved[63] == 44;
#elif defined(__riscv)
    word vl, vlenb;
    __asm__ volatile("vsetvli %0, zero, e8, m1, ta, ma; vmv.v.i v8, 9; .word 0;"
                     "csrr %0, vl; csrr %1, vlenb; vs1r.v v8, (%2)"
                     : "=&r"(vl), "=&r"(vlenb) : "r"(saved) : "v8", "memory");
    int correct = vl == vlenb && saved[0] == 9 && saved[vlenb - 1] == 42;
#else
#ifdef SIGNAL_LSX
    __asm__ volatile("vrepli.b $vr0, 9; .word 0xffffffff; vst $vr0, %0, 0" ::"r"(saved) : "memory");
#else
    __asm__ volatile("xvrepli.b $xr0, 9; .word 0xffffffff; xvst $xr0, %0, 0" ::"r"(saved) : "memory");
#endif
    int correct = saved[LOONG_LAST_BYTE] == 42;
#endif
    syscall4(EXIT, !(handled && correct), 0, 0, 0);
    __builtin_unreachable();
}
