/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_RISCV_VECTOR_HELPER_H
#define AEMU_RISCV_VECTOR_HELPER_H

#include "cpu.h"

typedef enum {
#define VECTOR(name, ...) RVV_OP_##name,
#include "vector-table.c.inc"
#undef VECTOR
} RVVOpcode;

void rvv_execute(CPURISCVState* env, RVVOpcode op, uint32_t insn);

#endif
