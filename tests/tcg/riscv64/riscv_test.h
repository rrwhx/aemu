/* Linux user-mode test environment for riscv-software-src/riscv-tests. */
#ifndef AEMU_RISCV_TEST_H
#define AEMU_RISCV_TEST_H
#define RVTEST_RV64U
#define RVTEST_RV64UF
#define RVTEST_RV32U
#define TESTNUM gp
#define RVTEST_CODE_BEGIN \
    .text;                \
    .balign 4;            \
    .globl _start;        \
    _start:
#define RVTEST_CODE_END
#define RVTEST_DATA_BEGIN \
    .balign 16;           \
    begin_signature:
#define RVTEST_DATA_END \
    end_signature:
#define RVTEST_PASS \
    li a0, 0;       \
    li a7, 93;      \
    ecall
#define RVTEST_FAIL \
    mv a0, TESTNUM; \
    li a7, 93;      \
    ecall
#endif
