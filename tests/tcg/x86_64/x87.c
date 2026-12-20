#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void dump(const char* name, const uint8_t state[512], const uint8_t mem[512],
                 int check_mem) {
    unsigned sw = state[2] | (state[3] << 8), top = (sw >> 11) & 7;
    printf("%s %02x%02x %04x %02x", name, state[1], state[0], sw, state[4]);
    for (unsigned i = 0; i < 8; i++) {
        /* FXSAVE stores logical ST(i) in slot i with physical tag bits. */
        if (!(state[4] & (1U << ((top + i) & 7)))) {
            continue;
        }
        putchar(' ');
        for (unsigned b = 0; b < 10; b++) {
            printf("%02x", state[32 + 16 * i + b]);
        }
    }
    if (check_mem) {
        putchar(' ');
        for (unsigned i = 0; i < 10; i++) {
            printf("%02x", mem[i]);
        }
    }
    putchar('\n');
}

int main(void) {
    static uint8_t state[512] __attribute__((aligned(64)));
    static uint8_t mem[512] __attribute__((aligned(64)));
#define CASE(name, prep, opcode, check_mem)                             \
    memset(mem, 0, sizeof(mem));                                        \
    asm volatile("fninit; fld1; fldz; " prep "xor %%eax,%%eax; " opcode \
                 "; fxsave64 (%%rsi); fninit" : : "D"(mem), "S"(state)  \
                 : "rax", "cc", "memory", "st", "st(1)");               \
    dump(name, state, mem, check_mem);
#include "x87-cases.inc"
#define SET_C1 "fnstenv (%%rdi); orw $0x200,4(%%rdi); fldenv (%%rdi); "
    CASE("fcomi-C1", SET_C1, "fcomi %%st(1)", 0)
    CASE("fucomi-C1", SET_C1, "fucomi %%st(1)", 0)
    CASE("fcomip-C1", SET_C1, "fcomip %%st(1)", 0)
    CASE("fucomip-C1", SET_C1, "fucomip %%st(1)", 0)
    CASE("fcom-C1", SET_C1, "fcom %%st(1)", 0)
    return 0;
}
