#!/usr/bin/env python3
# SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
# AEMU changes: take an explicit output filename.
# SPDX-License-Identifier: Apache-2.0
# AEMU changes: emit a plain C RV32 decode table.

# Generates _out/riscv_decode.h from the RISC-V instruction encoding table defined below.
import sys

# RV32IM encodings implemented by a Wormhole tile. The low two bits
# select RV32 versus Tensix instructions before this table is used.
riscv_decode_table = [
    (0x03, 'load',  (0, 1, 2, 4, 5)),
    (0x0f, 'fence', (0,)),
    (0x0f, 'fence_i', (1,)),
    (0x13, 'alu_imm', range(8)),
    (0x17, 'auipc', range(8)),
    (0x23, 'store', (0, 1, 2)),
    (0x33, 'alu', range(8)),
    (0x37, 'lui', range(8)),
    (0x63, 'branch', (0, 1, 4, 5, 6, 7)),
    (0x67, 'jalr', (0,)),
    (0x6f, 'jal', range(8)),
    (0x73, 'ecall_ebreak', (0,)),
]

table = ['unimplemented'] * 256
for opcode, handler, functs in riscv_decode_table:
    assert (opcode & 3) == 3
    for funct3 in functs:
        index = (opcode >> 2) | (funct3 << 5)
        assert table[index] == 'unimplemented'
        table[index] = handler

with open(sys.argv[1], 'w') as f:
    for entry in table:
        print(f'    rv32_{entry},', file=f)
