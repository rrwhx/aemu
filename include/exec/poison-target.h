#ifndef AEMU_POISON_TARGET_H
#define AEMU_POISON_TARGET_H

/* Compile-time checks for sources shared between guest architectures. */
#pragma GCC poison TARGET_I386 TARGET_X86_64 TARGET_AARCH64
#pragma GCC poison TARGET_RISCV64 TARGET_LOONGARCH64

#endif
