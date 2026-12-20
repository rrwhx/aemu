// SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: specialize RV32IM, C dispatch and shared memory helpers.

// Wormhole B0 RV32 tile interpreter.
// Quick references:
// https://csg.csail.mit.edu/6.375/6_375_2019_www/resources/riscv-spec.pdf
// https://five-embeddev.com/quickref/isa_ext.html

#include "sim.h"
#include "riscv_defines.h"
#define RISCV_I_IMM(inst) ((int32_t)(inst) >> 20)
#define RISCV_U_IMM(inst) ((int32_t)((inst) & 0xFFFFF000))
#define RISCV_S_IMM(inst) ((int32_t)(((inst) & 0xFE000000) | (((inst) & 0xF80) << 13)) >> 20)

void rv32_icache_invalidate(Rv32HartState *p_hart) {
}

// what the core's reset does to the caches: clears their valid bits
void rv32_reset_caches(Rv32HartState *p_hart) {
    rv32_icache_invalidate(p_hart);
}

void rv32_init(Rv32HartState *p_hart, char tile_type, uint32_t tile_id, uint32_t riscv_id) {
    memset(p_hart, 0, sizeof(Rv32HartState));
    p_hart->tile_type = tile_type;
    p_hart->tile_id = tile_id;
    p_hart->riscv_id = riscv_id;

    if (tile_type == 'T') {
        p_hart->p_sram = g_t_tiles[tile_id].sram;
        p_hart->sram_size = sizeof(g_t_tiles[tile_id].sram);
        p_hart->p_local_mem = g_t_tiles[tile_id].rv32_local_ram[riscv_id];
        p_hart->local_mem_base = RISCV_LOCAL_MEM_BASE;
        switch (riscv_id) {
            case RV32_ID_BRISC: p_hart->local_mem_size = BRISC_LOCAL_MEM_SIZE; break;
            case RV32_ID_TRISC0: p_hart->local_mem_size = TRISC_LOCAL_MEM_SIZE; break;
            case RV32_ID_TRISC1: p_hart->local_mem_size = TRISC_LOCAL_MEM_SIZE; break;
            case RV32_ID_TRISC2: p_hart->local_mem_size = TRISC_LOCAL_MEM_SIZE; break;
            case RV32_ID_NCRISC: p_hart->local_mem_size = NCRISC_LOCAL_MEM_SIZE; break;
            default: TTSIM_UNREACHABLE("riscv_id=%d", riscv_id);
        }
        TTSIM_ASSERT(p_hart->local_mem_size <= sizeof(g_t_tiles[tile_id].rv32_local_ram[riscv_id]));
    } else {
        TTSIM_ASSERT(tile_type == 'E', "tile_type=%c", tile_type);
        p_hart->p_sram = g_e_tiles[tile_id].sram;
        p_hart->sram_size = sizeof(g_e_tiles[tile_id].sram);
        p_hart->p_local_mem = g_e_tiles[tile_id].rv32_local_ram[riscv_id];
        p_hart->local_mem_base = RISCV_LOCAL_MEM_BASE;
        p_hart->local_mem_size = sizeof(g_e_tiles[tile_id].rv32_local_ram[riscv_id]);
    }

    rv32_reset_caches(p_hart);
}

static inline uint32_t mulh(uint32_t src0, uint32_t src1) {
    return (uint32_t)(((int64_t)((int32_t)src0) *
                        (int64_t)((int32_t)src1)) >> 32);
}

static inline uint32_t mulhsu(uint32_t src0, uint32_t src1) {
    return (uint32_t)(((int64_t)((int32_t)src0) *
                        (uint64_t)src1) >> 32);
}

static inline uint32_t mulhu(uint32_t src0, uint32_t src1) {
    return (uint32_t)(((uint64_t)src0 *
                        (uint64_t)src1) >> 32);
}

static inline uint32_t rv32_div(uint32_t src0, uint32_t src1) {
    if (src0 == 0x80000000u && src1 == UINT32_MAX) {
        return 0x80000000u; // signed overflow
    }
    return src1 ? (uint32_t)((int32_t)src0 / (int32_t)src1) : UINT32_MAX;
}

static inline uint32_t rv32_rem(uint32_t src0, uint32_t src1) {
    if (src0 == 0x80000000u && src1 == UINT32_MAX) {
        return 0; // signed overflow
    }
    return src1 ? (uint32_t)((int32_t)src0 % (int32_t)src1) : src0;
}

static void rv32_alu(Rv32HartState *p_hart, uint32_t inst) {
    uint32_t funct3 = extract32(inst, 12, 3);
    uint32_t r_dst = extract32(inst, 7, 5);
    uint32_t r_src0 = extract32(inst, 15, 5);
    uint32_t r_src1 = extract32(inst, 20, 5);
    uint32_t funct7 = inst >> 25;

    uint32_t src0 = p_hart->x_regs[r_src0];
    uint32_t src1 = p_hart->x_regs[r_src1];
    uint32_t value;
    switch ((funct3 << 7) | funct7) {
        case (0 << 7) |  0: value = src0 + src1; break; // ADD
        case (0 << 7) | 32: value = src0 - src1; break; // SUB
        case (1 << 7) |  0: value = src0 << (src1 & 31); break; // SLL
        case (2 << 7) |  0: value = (int32_t)src0 < (int32_t)src1; break; // SLT
        case (3 << 7) |  0: value = src0 < src1; break; // SLTU
        case (4 << 7) |  0: value = src0 ^ src1; break; // XOR
        case (5 << 7) |  0: value = src0 >> (src1 & 31); break; // SRL
        case (5 << 7) | 32: value = (uint32_t)((int32_t)src0 >> (src1 & 31)); break; // SRA
        case (6 << 7) |  0: value = src0 | src1; break; // OR
        case (7 << 7) |  0: value = src0 & src1; break; // AND
        case (0 << 7) |  1: value = src0 * src1; break; // MUL
        case (1 << 7) |  1: value = mulh(src0, src1); break; // MULH
        case (2 << 7) |  1: value = mulhsu(src0, src1); break; // MULHSU
        case (3 << 7) |  1: value = mulhu(src0, src1); break; // MULHU
        case (4 << 7) |  1: value = rv32_div(src0, src1); break; // DIV
        case (5 << 7) |  1: value = src1 ? (src0 / src1) : UINT32_MAX; break; // DIVU
        case (6 << 7) |  1: value = rv32_rem(src0, src1); break; // REM
        case (7 << 7) |  1: value = src1 ? (src0 % src1) : src0; break; // REMU
        default: TTSIM_ERROR(UndefinedBehavior, "funct3=%d funct7=%d", funct3, funct7);
    }
    if (r_dst) {
        p_hart->x_regs[r_dst] = value;
    }
}

static void rv32_alu_imm(Rv32HartState *p_hart, uint32_t inst) {
    uint32_t funct3 = extract32(inst, 12, 3);
    uint32_t r_dst = extract32(inst, 7, 5);
    uint32_t r_src = extract32(inst, 15, 5);
    int32_t imm = RISCV_I_IMM(inst);

    uint32_t src = p_hart->x_regs[r_src];
    uint32_t value;
    switch (funct3) {
        case 0: value = src + imm; break; // ADDI
        case 1:
            switch (imm) {
                case 0 ... 31: value = src << imm; break; // SLLI
                default: TTSIM_ERROR(UndefinedBehavior, "funct3=%d imm=0x%x", funct3, imm);
            }
            break;
        case 2: value = (int32_t)src < imm; break; // SLTI
        case 3: value = src < (uint32_t)imm; break; // SLTIU
        case 4: value = src ^ imm; break; // XORI
        case 5:
            switch (imm) {
                case 0 ... 31: value = src >> imm; break; // SRLI
                case 0x400 ... 0x41f: value = (uint32_t)((int32_t)src >> (imm & 31)); break; // SRAI
                default: TTSIM_ERROR(UndefinedBehavior, "funct3=%d imm=0x%x", funct3, imm);
            }
            break;
        case 6: value = src | imm; break; // ORI
        case 7: value = src & imm; break; // ANDI
        default: TTSIM_ERROR(UndefinedBehavior, "funct3=%d", funct3);
    }
    if (r_dst) {
        p_hart->x_regs[r_dst] = value;
    }
}

static uint8_t *get_local_mem_ptr(Rv32HartState *p_hart, uint32_t addr) {
    uint32_t local_mem_base = p_hart->local_mem_base;
    if ((addr >= local_mem_base) && (addr < local_mem_base + p_hart->local_mem_size)) {
        return &p_hart->p_local_mem[addr - local_mem_base];
    }
    return NULL;
}

/* funct3 encodes log2(size) in its low two bits and the unsigned
 * extension flag for loads in its high bit. Only word MMIO is supported. */
static void rv32_transfer(Rv32HartState *hart, uint32_t inst, bool store) {
    unsigned width = extract32(inst, 12, 2);
    unsigned reg = store ? extract32(inst, 20, 5) : extract32(inst, 7, 5);
    int32_t imm = store ? RISCV_S_IMM(inst) : RISCV_I_IMM(inst);
    uint32_t addr = hart->x_regs[extract32(inst, 15, 5)] + imm;
    uint32_t value = hart->x_regs[reg];
    TTSIM_VERIFY(!(addr & ((1u << width) - 1)), NonContractualBehavior, "unaligned addr=0x%x", addr);
    uint8_t *p = addr < hart->sram_size ? &hart->p_sram[addr] : get_local_mem_ptr(hart, addr);
    if (p) {
        if (store) {
            stm_p(p, MO_LE | width, value);
        } else {
            value = ldm_p(p, MO_LE | width);
            if (!(inst & (1u << 14))) {
                value = sextract32(value, 0, 8 << width);
            }
        }
    } else {
        TTSIM_VERIFY(width == 2, UnsupportedFunctionality, "narrow MMIO addr=0x%x", addr);
        bool done;
        if (store) {
            done = tile_mmio_wr32(hart->tile_type, hart->tile_id, hart->riscv_id, addr, value);
        } else {
            MmioRead result = tile_mmio_rd32(hart->tile_type, hart->tile_id, hart->riscv_id, addr);
            done = result.done;
            value = result.data;
        }
        if (!done) {
            hart->pc -= 4; // replay on a stalled device
            return;
        }
    }
    if (!store && reg) {
        hart->x_regs[reg] = value;
    }
}

static void rv32_load(Rv32HartState *hart, uint32_t inst) {
    rv32_transfer(hart, inst, false);
}

static void rv32_store(Rv32HartState *hart, uint32_t inst) {
    rv32_transfer(hart, inst, true);
}

static void rv32_auipc(Rv32HartState *p_hart, uint32_t inst) {
    uint32_t r_dst = extract32(inst, 7, 5);
    int32_t imm = RISCV_U_IMM(inst);
    if (r_dst) {
        p_hart->x_regs[r_dst] = p_hart->pc - 4 + imm; // pc is really pc_plus_4 here
    }
}

static void rv32_lui(Rv32HartState *p_hart, uint32_t inst) {
    uint32_t r_dst = extract32(inst, 7, 5);
    int32_t imm = RISCV_U_IMM(inst);
    if (r_dst) {
        p_hart->x_regs[r_dst] = imm;
    }
}

static void rv32_jalr(Rv32HartState *p_hart, uint32_t inst) {
    uint32_t r_dst = extract32(inst, 7, 5);
    uint32_t r_src = extract32(inst, 15, 5);
    int32_t imm = RISCV_I_IMM(inst);

    uint32_t pc_plus_4 = p_hart->pc; // pc is really pc_plus_4 here
    uint32_t target_pc = (p_hart->x_regs[r_src] + imm) & ~1u; // always clear LSB
    TTSIM_VERIFY(!(target_pc & 3), UndefinedBehavior, "unaligned target_pc=0x%llx", (uint64_t)target_pc);
    if (r_dst) {
        p_hart->x_regs[r_dst] = pc_plus_4;
    }
    p_hart->pc = target_pc;
}

static void rv32_jal(Rv32HartState *p_hart, uint32_t inst) {
    uint32_t r_dst = extract32(inst, 7, 5);
    // XXX can optimize this imm decode
    uint32_t imm = 0;
    imm |= ((inst >> 21) & 0x3FF) << 1; // imm[10:1] at inst[30:21]
    imm |= ((inst >> 20) & 1) << 11; // imm[11] at inst[20]
    imm |= inst & 0x000FF000; // imm[19:12] at inst[19:12]
    imm |= ((inst >> 31) & 1) << 20; // imm[20] at inst[31]
    imm = (int32_t)((int32_t)(imm << 11)) >> 11; // sign extend imm[20] to imm[31:21] or imm[63:21]

    uint32_t pc_plus_4 = p_hart->pc;
    if (r_dst) {
        p_hart->x_regs[r_dst] = pc_plus_4;
    }
    uint32_t pc = pc_plus_4 - 4;
    uint32_t target_pc = pc + imm;
    TTSIM_VERIFY(!(target_pc & 3), UndefinedBehavior, "unaligned target_pc=0x%llx", (uint64_t)target_pc);
    p_hart->pc = target_pc;
}

static void rv32_branch(Rv32HartState *p_hart, uint32_t inst) {
    uint32_t r_src0 = extract32(inst, 15, 5);
    uint32_t r_src1 = extract32(inst, 20, 5);
    // XXX can optimize this imm decode; could also move inside "if taken"?
    uint32_t imm = 0;
    imm |= ((inst >> 8) & 15) << 1; // imm[4:1] at inst[11:8]
    imm |= ((inst >> 25) & 0x3F) << 5; // imm[10:5] at inst[30:25]
    imm |= ((inst >> 7) & 1) << 11; // imm[11] at inst[7]
    imm |= ((inst >> 31) & 1) << 12; // imm[12] at inst[31]
    imm = (int32_t)((int32_t)(imm << 19)) >> 19; // sign extend imm[12] to imm[31:12] or imm[63:12]

    uint32_t src0 = p_hart->x_regs[r_src0];
    uint32_t src1 = p_hart->x_regs[r_src1];
    uint32_t pc = p_hart->pc - 4; // pc is really pc_plus_4 here
    bool taken;
    switch (extract32(inst, 12, 3)) {
        case 0: taken = src0 == src1; break;
        case 1: taken = src0 != src1; break;
        case 4: taken = (int32_t)src0 < (int32_t)src1; break;
        case 5: taken = (int32_t)src0 >= (int32_t)src1; break;
        case 6: taken = src0 < src1; break;
        case 7: taken = src0 >= src1; break;
        default: TTSIM_ERROR_NOFMT(UndefinedBehavior);
    }
    if (taken) {
        uint32_t target_pc = pc + imm;
        TTSIM_VERIFY(!(target_pc & 3), UndefinedBehavior, "unaligned target_pc=0x%llx", (uint64_t)target_pc);
        p_hart->pc = target_pc;

    }
}

// A T tile core that executes PAUSE is waiting for another agent, so it sits out a few clocks, which only delays it
static void rv32_pause(Rv32HartState *p_hart) {
    if (p_hart->tile_type == 'T') {
        TensixTile *p_tile = &g_t_tiles[p_hart->tile_id];
        if (!((p_tile->rv32_cores_active >> p_hart->riscv_id) & 1)) {
            return; // put into reset earlier in this clock, so it stays there
        }
        p_tile->rv32_cores_active &= ~(1 << p_hart->riscv_id);
        p_tile->rv32_cores_paused |= 1 << p_hart->riscv_id;
        g_chip->t_tile_cores_paused = true;
    }
}

static void rv32_fence(Rv32HartState *p_hart, uint32_t inst) {
    if (inst == 0x0100000F) { // PAUSE, which promises no ordering
        rv32_pause(p_hart);
        return;
    }
    TTSIM_ERROR(UnsupportedFunctionality, "fence instructions do not enforce memory ordering on Wormhole and should not be used");
}

static void rv32_fence_i(Rv32HartState *p_hart, uint32_t inst) {
    TTSIM_ERROR(UnsupportedFunctionality, "fence.i does not flush the instruction cache on babyrisc and should not be used");
}

static void rv32_ecall_ebreak(Rv32HartState *p_hart, uint32_t inst) {
    if (inst == 0x73) {
        TTSIM_ERROR(UnsupportedFunctionality, "ecall"); // pauses the core for a debugger, as EBREAK does
    } else {
        TTSIM_ERROR(UnsupportedFunctionality, "inst=0x%x", inst);
    }
}

static void rv32_tti(Rv32HartState *p_hart, uint32_t inst) {
    TTSIM_VERIFY(p_hart->tile_type == 'T', UndefinedBehavior, "tile_type=%c", p_hart->tile_type);
    uint32_t riscv_id = p_hart->riscv_id;
    bool bypass_mop_expander = false;
    uint32_t tensix_id;
    uint32_t pipe;
    if (riscv_id == RV32_ID_BRISC) {
        pipe = 0; // this writes the MMIO aperture for pipe 0
        bypass_mop_expander = true;
    } else {
        _Static_assert(RV32_ID_TRISC1 == RV32_ID_TRISC0 + 1, "TRISC IDs must be consecutive");
        _Static_assert(RV32_ID_TRISC2 == RV32_ID_TRISC0 + 2, "TRISC IDs must be consecutive");
        TTSIM_VERIFY((riscv_id >= RV32_ID_TRISC0) && (riscv_id <= RV32_ID_TRISC2), UndefinedBehavior, "riscv_id=%d", riscv_id);
        pipe = riscv_id - RV32_ID_TRISC0;
    }
    tensix_id = 0;

    TensixState *p_tensix = &g_t_tiles[p_hart->tile_id].tensix[tensix_id];
    if (tensix_can_push_inst(p_tensix, pipe, bypass_mop_expander)) {
        uint32_t tensix_inst = (inst << 30) | (inst >> 2);
        tensix_push_inst(p_tensix, pipe, tensix_inst, bypass_mop_expander);
    } else {
        p_hart->pc -= 4; // replay TTI instruction
    }
}

static void rv32_unimplemented(Rv32HartState *p_hart, uint32_t inst) {
    TTSIM_ERROR(UndefinedBehavior, "could not decode instruction inst=0x%x at pc=0x%llx", inst, (uint64_t)(p_hart->pc - 4));
}

typedef void (*DecodeAndExecuteFunc)(Rv32HartState *p_hart, uint32_t inst);

static const DecodeAndExecuteFunc s_decode_table[256] = {
#include "riscv_decode.h"
};

void rv32_step(Rv32HartState *p_hart) {
    uint32_t pc = p_hart->pc;
    uint32_t inst;
    TTSIM_VERIFY(!(pc & 3), UndefinedBehavior, "unaligned pc=0x%x", pc);
    if (pc >= p_hart->sram_size) {
        if ((pc >= RV32_IRAM_BASE) && (pc < RV32_IRAM_BASE + RV32_IRAM_SIZE)) {
            if (p_hart->riscv_id == RV32_ID_NCRISC) {
                inst = ldl_le_p(&g_t_tiles[p_hart->tile_id].ncrisc_iram[pc - RV32_IRAM_BASE]);
            } else if (p_hart->tile_type == 'E') {
                inst = ldl_le_p(&g_e_tiles[p_hart->tile_id].erisc_iram[pc - RV32_IRAM_BASE]);
            } else {
                TTSIM_ERROR(UndefinedBehavior, "invalid pc=0x%llx", (uint64_t)pc);
            }
        } else {
            TTSIM_ERROR(UndefinedBehavior, "invalid pc=0x%llx", (uint64_t)pc);
        }
    } else {
        inst = ldl_le_p(&p_hart->p_sram[pc]);
    }
    p_hart->pc = pc + 4; // faster to do this here; requires some fixes downstream for instructions that reference PC

    if ((inst & 3) == 3) { // RISCV
        uint32_t opcode = ((inst >> 2) & 31) | ((inst & 0x7000) >> 7);
        s_decode_table[opcode](p_hart, inst);
    } else {
        rv32_tti(p_hart, inst);
    }
}
