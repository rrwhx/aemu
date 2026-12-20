/* Linux-user RVA23U64 environment checks. Build without target libc. */
#include <stdint.h>
#include "hwprobe.h"

static unsigned char blocks[192] __attribute__((aligned(64)));
static unsigned char pages[8192] __attribute__((aligned(4096)));
static uint64_t area[8] __attribute__((aligned(64)));
static struct riscv_hwprobe pairs[7];

static long call(long nr, long a, long b, long c, long d, long e) {
    register long x10 asm("a0") = a;
    register long x11 asm("a1") = b;
    register long x12 asm("a2") = c;
    register long x13 asm("a3") = d;
    register long x14 asm("a4") = e;
    register long x15 asm("a5") = 0;
    register long x17 asm("a7") = nr;
    asm volatile("ecall" : "+r"(x10)
                 : "r"(x11), "r"(x12), "r"(x13), "r"(x14), "r"(x15), "r"(x17) : "memory");
    return x10;
}

static int test(void) {
    const unsigned long tag = 0x59UL << 57;
    const unsigned long required =
        RISCV_HWPROBE_IMA_V | RISCV_HWPROBE_EXT_ZKT | RISCV_HWPROBE_EXT_ZVKT |
        RISCV_HWPROBE_EXT_SUPM | RISCV_HWPROBE_EXT_ZICBOM | RISCV_HWPROBE_EXT_ZICBOZ;
    uint64_t x, y, z, counts[4];

    asm volatile("rdcycle %0; rdinstret %1; rdtime %2; rdcycle %3"
                 : "=r"(counts[0]), "=r"(counts[1]), "=r"(counts[2]), "=r"(counts[3]));
    if (counts[1] != counts[0] + 1 || counts[3] != counts[0] + 3) {
        return 1;
    }
    uint64_t ts[2], later;
    if (call(113, 1, (long)ts, 0, 0, 0)) {
        return 1; /* CLOCK_MONOTONIC */
    }
    asm volatile("rdtime %0" : "=r"(later)::"memory");
    uint64_t sample = ts[0] * 1000000000 + ts[1];
    if (counts[2] > sample || later < sample) {
        return 1;
    }
    asm volatile("csrr %0, hpmcounter3; csrr %1, hpmcounter31" : "=r"(x), "=r"(y));
    if (x || y) {
        return 2;
    }

    for (unsigned i = 0; i < sizeof(blocks); i++) {
        blocks[i] = 0xbd;
    }
    asm volatile("cbo.clean (%0); cbo.inval (%0); cbo.flush (%0); cbo.zero (%0)" ::"r"(blocks + 87) : "memory");
    for (unsigned i = 0; i < sizeof(blocks); i++) {
        if (blocks[i] != (i >= 64 && i < 128 ? 0 : 0xbd)) {
            return 3;
        }
    }
    asm volatile("prefetch.r 0(zero); prefetch.w 0(zero); prefetch.i 0(zero)");

    /* One naturally aligned 64-byte reservation. A store outside it permits
       SC, while our implementation invalidates it for stores to the block. */
    asm volatile("lr.d %0,(%2); sd zero,64(%2); sc.d %1,%3,(%2)"
                 : "=&r"(x), "=&r"(y) : "r"(blocks + 64), "r"(UINT64_C(1234)) : "memory");
    if (y) {
        return 4;
    }
    asm volatile("lr.d %0,(%2); sb zero,47(%2); sc.d %1,zero,(%2)"
                 : "=&r"(x), "=&r"(y) : "r"(blocks + 64) : "memory");
    if (x != 1234 || !y) {
        return 5;
    }
    /* Exercise the naturally misaligned scalar data path. */
    asm volatile("sd %2,1(%1); ld %0,1(%1)"
                 : "=&r"(x) : "r"(blocks), "r"(UINT64_C(0xfedcba9876543210)) : "memory");
    if (x != UINT64_C(0xfedcba9876543210)) {
        return 6;
    }

    /* Linux prctl's PMLEN is a lower bound. Check invalid input separately. */
    if (call(167, 56, 0, 0, 0, 0) || call(167, 55, 1, 0, 0, 0) != -22 ||
        call(167, 55, (17UL << 24) | 1, 0, 0, 0) != -22 ||
        call(167, 55, (2UL << 24) | 1, 0, 0, 0) || call(167, 56, 0, 0, 0, 0) != ((7L << 24) | 1)) {
        return 7;
    }
    uintptr_t tagged_area = (uintptr_t)area | tag;
    asm volatile("sd %1,(%0); lr.d %2,(%0); sc.d %3,%1,(%4)"
                 : "+r"(tagged_area), "+r"(counts[0]), "=&r"(x), "=&r"(y)
                 : "r"(area) : "memory");
    if (x != counts[0] || y) {
        return 8;
    }

    pairs[0].key = RISCV_HWPROBE_KEY_IMA_EXT_0;
    pairs[1].key = RISCV_HWPROBE_KEY_ZICBOM_BLOCK_SIZE;
    pairs[2].key = RISCV_HWPROBE_KEY_ZICBOZ_BLOCK_SIZE;
    pairs[3].key = RISCV_HWPROBE_KEY_ZICBOP_BLOCK_SIZE;
    pairs[4].key = RISCV_HWPROBE_KEY_TIME_CSR_FREQ;
    pairs[5].key = -11;
    uintptr_t tagged_pairs = (uintptr_t)pairs | tag;
    if (call(258, tagged_pairs, 6, 0, 0, 0) || (pairs[0].value & required) != required ||
        pairs[1].value != 64 || pairs[2].value != 64 || pairs[3].value != 64 ||
        pairs[4].value != 1000000000 || pairs[5].key != -1 || pairs[5].value) {
        return 9;
    }
    x = 0;
    pairs[0].value = required;
    if (call(258, tagged_pairs, 1, 8, (uintptr_t)&x | tag, 1) || x != 1) {
        return 10;
    }
    pairs[0].value = RISCV_HWPROBE_EXT_ZACAS;
    if (call(258, tagged_pairs, 1, 8, (uintptr_t)&x | tag, 1) || x) {
        return 11;
    }
    if (call(258, 0, 1, 0, 0, 0) != -14 || call(258, tagged_pairs, 1, 0, 0, 2) != -22) {
        return 12;
    }

    /* Both the iovec array and its entries may carry independent tags. */
    static const char message[] = "tagged writev OK\n";
    unsigned long iov[] = {(uintptr_t)message | tag, sizeof(message) - 1};
    if (call(66, 1, (uintptr_t)iov | tag, 1, 0, 0) != sizeof(message) - 1) {
        return 13;
    }

    asm volatile("vsetivli zero,2,e32,m1,tu,mu; vle32ff.v v8,(%1); csrr %0,vl"
                 : "=r"(z) : "r"(tagged_area) : "memory");
    if (z != 2) {
        return 14;
    }
    if (call(167, 55, (8UL << 24) | 1, 0, 0, 0) || call(167, 56, 0, 0, 0, 0) != ((16L << 24) | 1)) {
        return 15;
    }
    if (call(167, 55, 0, 0, 0, 0) || call(167, 56, 0, 0, 0, 0)) {
        return 16;
    }

    /* A misaligned access is legal even across two accessible pages. */
    asm volatile("sd %2,(%1); ld %0,(%1)"
                 : "=&r"(x) : "r"(pages + 4093), "r"(UINT64_C(0xfedcba9876543210))
                 : "memory");
    if (x != UINT64_C(0xfedcba9876543210)) {
        return 17;
    }
    /* Cache management is permitted on either a readable or a writable block. */
    for (long prot = 1; prot <= 2; prot++) {
        if (call(226, (uintptr_t)pages, 4096, prot, 0, 0)) {
            return 18;
        }
        asm volatile("cbo.clean (%0); cbo.inval (%0); cbo.flush (%0)" ::"r"(pages) : "memory");
    }
    return 0;
}

void _start(void) {
    call(93, test(), 0, 0, 0, 0);
    __builtin_unreachable();
}
