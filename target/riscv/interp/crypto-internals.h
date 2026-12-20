/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_RISCV_CRYPTO_INTERNALS_H
#define AEMU_RISCV_CRYPTO_INTERNALS_H

#include "qemu/isa-crypto.h"
#include "exec/insn-ops.h"

uint32_t riscv_aes_key_subword(uint32_t word, unsigned round);

#endif
