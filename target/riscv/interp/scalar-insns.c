/* Scalar integer extensions required by RVA23U64. All shifts and address
 * arithmetic below operate on unsigned bit patterns modulo XLEN. */

#include "qemu/osdep.h"
#include "data-access.h"
#include "insns.h"

#define EXT(name) (riscv_cpu_cfg(env)->ext_##name)

GPR_INSN_IF(add_uw, EXT(zba), (uint32_t)RS1 + RS2)
GPR_INSN_IF(sh1add, EXT(zba), (RS1 << 1) + RS2)
GPR_INSN_IF(sh2add, EXT(zba), (RS1 << 2) + RS2)
GPR_INSN_IF(sh3add, EXT(zba), (RS1 << 3) + RS2)
GPR_INSN_IF(sh1add_uw, EXT(zba), ((uint64_t)(uint32_t)RS1 << 1) + RS2)
GPR_INSN_IF(sh2add_uw, EXT(zba), ((uint64_t)(uint32_t)RS1 << 2) + RS2)
GPR_INSN_IF(sh3add_uw, EXT(zba), ((uint64_t)(uint32_t)RS1 << 3) + RS2)
GPR_INSN_IF(slli_uw, EXT(zba), (uint64_t)(uint32_t)RS1 << a->shamt)
GPR_INSN_IF(andn, EXT(zbb) || EXT(zbkb), RS1 & ~RS2)
GPR_INSN_IF(orn, EXT(zbb) || EXT(zbkb), RS1 | ~RS2)
GPR_INSN_IF(xnor, EXT(zbb) || EXT(zbkb), ~(RS1 ^ RS2))
GPR_INSN_IF(max, EXT(zbb), MAX((int64_t)RS1, (int64_t)RS2))
GPR_INSN_IF(maxu, EXT(zbb), MAX(RS1, RS2))
GPR_INSN_IF(min, EXT(zbb), MIN((int64_t)RS1, (int64_t)RS2))
GPR_INSN_IF(minu, EXT(zbb), MIN(RS1, RS2))
GPR_INSN_IF(clz, EXT(zbb), clz64(RS1))
GPR_INSN_IF(clzw, EXT(zbb), clz32((uint32_t)RS1))
GPR_INSN_IF(ctz, EXT(zbb), ctz64(RS1))
GPR_INSN_IF(ctzw, EXT(zbb), ctz32((uint32_t)RS1))
GPR_INSN_IF(cpop, EXT(zbb), ctpop64(RS1))
GPR_INSN_IF(cpopw, EXT(zbb), ctpop32((uint32_t)RS1))
GPR_INSN_IF(sext_b, EXT(zbb), (int8_t)RS1)
GPR_INSN_IF(sext_h, EXT(zbb), (int16_t)RS1)
GPR_INSN_IF(zext_h_64, EXT(zbb), (uint16_t)RS1)
GPR_INSN_IF(rev8_64, EXT(zbb) || EXT(zbkb), __builtin_bswap64(RS1))
GPR_INSN_IF(rol, EXT(zbb) || EXT(zbkb), rol64(RS1, RS2 & 63))
GPR_INSN_IF(ror, EXT(zbb) || EXT(zbkb), ror64(RS1, RS2 & 63))
GPR_INSN_IF(rori, EXT(zbb) || EXT(zbkb), ror64(RS1, a->shamt))
GPR_INSN_IF(rolw, EXT(zbb) || EXT(zbkb), (int32_t)rol32(RS1, RS2 & 31))
GPR_INSN_IF(rorw, EXT(zbb) || EXT(zbkb), (int32_t)ror32(RS1, RS2 & 31))
GPR_INSN_IF(roriw, EXT(zbb) || EXT(zbkb), (int32_t)ror32(RS1, a->shamt))

GPR_INSN_IF(orc_b, EXT(zbb), or_combine_bytes(RS1))
GPR_INSN_IF(bclr, EXT(zbs), RS1 & ~(UINT64_C(1) << (RS2 & 63)))
GPR_INSN_IF(bclri, EXT(zbs), RS1 & ~(UINT64_C(1) << a->shamt))
GPR_INSN_IF(bset, EXT(zbs), RS1 | (UINT64_C(1) << (RS2 & 63)))
GPR_INSN_IF(bseti, EXT(zbs), RS1 | (UINT64_C(1) << a->shamt))
GPR_INSN_IF(binv, EXT(zbs), RS1 ^ (UINT64_C(1) << (RS2 & 63)))
GPR_INSN_IF(binvi, EXT(zbs), RS1 ^ (UINT64_C(1) << a->shamt))
GPR_INSN_IF(bext, EXT(zbs), (RS1 >> (RS2 & 63)) & 1)
GPR_INSN_IF(bexti, EXT(zbs), (RS1 >> a->shamt) & 1)
GPR_INSN_IF(czero_eqz, EXT(zicond), RS2 == 0 ? 0 : RS1)
GPR_INSN_IF(czero_nez, EXT(zicond), RS2 != 0 ? 0 : RS1)
GPR_INSN(mulhsu, (uint64_t)(((__int128)(int64_t)RS1 * RS2) >> 64))

/* Zimop writes zero. Its compressed forms only name x0. */
GPR_INSN_IF(mop_r_n, EXT(zimop), 0)
GPR_INSN_IF(mop_rr_n, EXT(zimop), 0)
GPR_INSN_IF(c_mul, EXT(zcb), RS1* RS2)
GPR_INSN_IF(c_not, EXT(zcb), ~RS1)
GPR_INSN_IF(c_sext_b, EXT(zcb), (int8_t)RS1)
GPR_INSN_IF(c_sext_h, EXT(zcb), (int16_t)RS1)
GPR_INSN_IF(c_zext_b, EXT(zcb), (uint8_t)RS1)
GPR_INSN_IF(c_zext_h, EXT(zcb), (uint16_t)RS1)
GPR_INSN_IF(c_zext_w, EXT(zcb), (uint32_t)RS1)
GPR_INSN_IF(c_lbu, EXT(zcb), riscv_ld(env, get_address(env, a->rs1, a->imm), 1))
GPR_INSN_IF(c_lhu, EXT(zcb), riscv_ld(env, get_address(env, a->rs1, a->imm), 2))
GPR_INSN_IF(c_lh, EXT(zcb), (int16_t)riscv_ld(env, get_address(env, a->rs1, a->imm), 2))

bool trans_c_sb(DisasContext* env, arg_c_sb* a) {
    if (!EXT(zcb)) {
        return false;
    }
    riscv_st(env, get_address(env, a->rs1, a->imm), 1, RS2);
    return true;
}

bool trans_c_sh(DisasContext* env, arg_c_sh* a) {
    if (!EXT(zcb)) {
        return false;
    }
    riscv_st(env, get_address(env, a->rs1, a->imm), 2, RS2);
    return true;
}

bool trans_c_mop_n(DisasContext* env, arg_c_mop_n* a) {
    return EXT(zcmop);
}

#undef EXT
