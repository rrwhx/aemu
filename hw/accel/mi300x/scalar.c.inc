/* SALU. All pairs are little-endian, including EXEC and VCC. */
static uint64_t logic_op(unsigned op, uint64_t a, uint64_t b)
{
    switch (op) {
    case 0: return a & b;
    case 1: return a | b;
    case 2: return a ^ b;
    case 3: return a & ~b;
    case 4: return a | ~b;
    case 5: return ~(a & b);
    case 6: return ~(a | b);
    default: return ~(a ^ b);
    }
}

static bool scalar_compare(unsigned op, uint32_t a, uint32_t b)
{
    if (op < 6) {
        a ^= 0x80000000;
        b ^= 0x80000000;
    }
    switch (op % 6) {
    case 0: return a == b;
    case 1: return a != b;
    case 2: return a > b;
    case 3: return a >= b;
    case 4: return a < b;
    default: return a <= b;
    }
}

static uint64_t bit_field(uint64_t value, unsigned offset, unsigned count,
                          unsigned width, bool sign)
{
    offset &= width - 1;
    count = MIN(count, width - offset);
    if (!count) {
        return 0;
    }
    return sign ? (uint64_t)sextract64(value, offset, count) : extract64(value, offset, count);
}

static bool sop1(Wave *w, unsigned op, unsigned dst, unsigned src, uint32_t literal)
{
    bool wide = op & 1;
    uint64_t a = scalar(w, src, wide || (op >= S_GETPC_B64 && op <= S_XNOR_SAVEEXEC_B64) ||
                       op >= S_ANDN1_SAVEEXEC_B64 ? 64 : 32, literal);
    uint64_t exec = s64(w, SGPR_EXEC);
    uint64_t mask = wide ? UINT64_MAX : UINT32_MAX;
    uint64_t val = 0;
    switch (op) {
    case S_CMOV_B32: case S_CMOV_B64:
        if (!w->scc) {
            return true;
        }
        /* fall through */
    case S_MOV_B32: case S_MOV_B64:
        val = a;
        break;
    case S_NOT_B32: case S_NOT_B64:
        val = ~a;
        w->scc = val & mask;
        break;
    case S_WQM_B32: case S_WQM_B64:
    case S_QUADMASK_B32: case S_QUADMASK_B64:
        for (unsigned i = 0; i < (wide ? 64 : 32); i += 4) {
            if ((a >> i) & 15) {
                val |= op < S_QUADMASK_B32 ? UINT64_C(15) << i : UINT64_C(1) << (i / 4);
            }
        }
        w->scc = val != 0;
        break;
    case S_BREV_B32: case S_BREV_B64:
        val = wide ? revbit64(a) : revbit32(a);
        break;
    case S_BCNT0_I32_B32 ... S_BCNT1_I32_B64:
        val = ctpop64((op < S_BCNT1_I32_B32 ? ~a : a) & mask);
        w->scc = val != 0;
        wide = false;
        break;
    case S_FF0_I32_B32 ... S_FLBIT_I32_I64:
        a &= mask;
        if (op < S_FF1_I32_B32 || (op >= S_FLBIT_I32 && a > (mask >> 1))) {
            a ^= mask;
        }
        val = !a ? -1 : op < S_FLBIT_I32_B32 ? ctz64(a) : wide ? clz64(a) : clz32(a);
        wide = false;
        break;
    case S_SEXT_I32_I8: case S_SEXT_I32_I16:
        val = wide ? (int16_t)a : (int8_t)a;
        wide = false;
        break;
    case S_BITSET0_B32 ... S_BITSET1_B64: {
        uint64_t bit = UINT64_C(1) << (a & (wide ? 63 : 31));
        val = s64(w, dst);
        val = op < S_BITSET1_B32 ? val & ~bit : val | bit;
        break;
    }
    case S_GETPC_B64: case S_SETPC_B64: case S_SWAPPC_B64:
        val = w->pc;
        if (op != S_GETPC_B64) {
            w->pc = a;
        }
        if (op == S_SETPC_B64) {
            return true;
        }
        wide = true;
        break;
    case S_AND_SAVEEXEC_B64 ... S_XNOR_SAVEEXEC_B64:
    case S_ANDN1_SAVEEXEC_B64 ... S_ANDN2_WREXEC_B64:
        if (op <= S_XNOR_SAVEEXEC_B64) {
            val = logic_op(op - S_AND_SAVEEXEC_B64, a, exec);
        } else if (op == S_ORN1_SAVEEXEC_B64) {
            val = ~a | exec;
        } else {
            val = op == S_ANDN2_WREXEC_B64 ? a & ~exec : ~a & exec;
        }
        set_s64(w, SGPR_EXEC, val);
        w->scc = val != 0;
        if (op < S_ANDN1_WREXEC_B64) {
            val = exec;
        }
        wide = true;
        break;
    case S_MOVRELS_B32: case S_MOVRELS_B64:
        val = s64(w, (src + w->s[SGPR_M0]) & 127);
        break;
    case S_MOVRELD_B32: case S_MOVRELD_B64:
        dst = (dst + w->s[SGPR_M0]) & 127;
        val = a;
        break;
    case S_ABS_I32:
        val = (int32_t)a < 0 ? -a : a;
        w->scc = (uint32_t)val != 0;
        break;
    case S_BITREPLICATE_B64_B32:
        for (unsigned i = 0; i < 32; i++) {
            val |= ((a >> i) & 1) * 3 << (i * 2);
        }
        break;
    default: return false;
    }
    if (wide) {
        set_s64(w, dst, val);
    } else {
        w->s[dst] = val;
    }
    return true;
}

static bool sop2(Wave *w, unsigned op, unsigned dst, uint64_t x, uint64_t y)
{
    bool wide = op & 1;
    uint32_t a = x, b = y;
    uint64_t val;
    switch (op) {
    case S_ADD_U32: case S_ADDC_U32:
        val = (uint64_t)a + b + (op == S_ADDC_U32 && w->scc);
        w->scc = val >> 32;
        break;
    case S_SUB_U32: case S_SUBB_U32:
        val = (uint64_t)a - b - (op == S_SUBB_U32 && w->scc);
        w->scc = val >> 32;
        break;
    case S_ADD_I32: case S_SUB_I32:
        val = op == S_ADD_I32 ? a + b : a - b;
        w->scc = ((a ^ val) & (a ^ (op == S_ADD_I32 ? ~b : b))) >> 31;
        break;
    case S_MIN_I32 ... S_MAX_U32:
        w->scc = scalar_compare((wide ? 6 : 0) + (op < S_MAX_I32 ? 4 : 2), a, b);
        val = w->scc ? a : b;
        break;
    case S_CSELECT_B32: case S_CSELECT_B64:
        val = w->scc ? x : y;
        break;
    case S_AND_B32 ... S_XNOR_B64:
        val = logic_op((op - S_AND_B32) >> 1, x, y);
        break;
    case S_LSHL_B32: case S_LSHL_B64: val = x << (b & (wide ? 63 : 31)); break;
    case S_LSHR_B32: case S_LSHR_B64: val = wide ? x >> (b & 63) : a >> (b & 31); break;
    case S_ASHR_I32: case S_ASHR_I64:
        val = wide ? (int64_t)x >> (b & 63) : (int32_t)a >> (b & 31);
        break;
    case S_BFM_B32: case S_BFM_B64:
        val = ((UINT64_C(1) << (a & (wide ? 63 : 31))) - 1) << (b & (wide ? 63 : 31));
        break;
    case S_MUL_I32: val = a * b; break;
    case S_BFE_U32 ... S_BFE_I64:
        wide = op >= S_BFE_U64;
        val = bit_field(x, b, (b >> 16) & 127, wide ? 64 : 32, !(op & 1));
        break;
    case S_ABSDIFF_I32:
        val = (int32_t)a > (int32_t)b ? a - b : b - a;
        w->scc = val != 0;
        break;
    case S_MUL_HI_U32: val = ((uint64_t)a * b) >> 32; break;
    case S_MUL_HI_I32: val = ((int64_t)(int32_t)a * (int32_t)b) >> 32; break;
    case S_LSHL1_ADD_U32 ... S_LSHL4_ADD_U32:
        val = ((uint64_t)a << (op - S_LSHL1_ADD_U32 + 1)) + b;
        w->scc = val >> 32;
        break;
    case S_PACK_LL_B32_B16: val = (a & 65535) | (b << 16); break;
    case S_PACK_LH_B32_B16: val = (a & 65535) | (b & 0xffff0000); break;
    case S_PACK_HH_B32_B16: val = (a >> 16) | (b & 0xffff0000); break;
    default: return false;
    }
    wide &= (op >= S_CSELECT_B32 && op <= S_BFM_B64) || op == S_BFE_U64 || op == S_BFE_I64;
    if ((op >= S_AND_B32 && op <= S_ASHR_I64) || (op >= S_BFE_U32 && op <= S_BFE_I64)) {
        w->scc = wide ? val : (uint32_t)val;
    }
    if (wide) {
        set_s64(w, dst, val);
    } else {
        w->s[dst] = val;
    }
    return true;
}

static bool sopp(MI300X *s, Wave *w, unsigned op, int16_t imm)
{
    bool branch;
    switch (op) {
    case S_NOP: case S_WAITCNT: case S_ICACHE_INV: case S_SLEEP: case S_SETPRIO:
        return true;
    case S_ENDPGM: case S_ENDPGM_SAVED:
        s->active &= ~(1u << s->wave_id);
        return true;
    case S_BARRIER:
        s->waiting |= 1u << s->wave_id;
        return true;
    case S_BRANCH: branch = true; break;
    case S_CBRANCH_SCC0: case S_CBRANCH_SCC1:
        branch = w->scc == (op & 1);
        break;
    case S_CBRANCH_VCCZ: case S_CBRANCH_VCCNZ:
        branch = !!s64(w, SGPR_VCC) == (op & 1);
        break;
    case S_CBRANCH_EXECZ: case S_CBRANCH_EXECNZ:
        branch = !!s64(w, SGPR_EXEC) == (op & 1);
        break;
    default: return false;
    }
    if (branch) {
        w->pc += imm * 4;
    }
    return true;
}

static bool sopk(MI300X *s, Wave *w, unsigned op, unsigned dst, int16_t imm)
{
    uint32_t a = w->s[dst];
    switch (op) {
    case S_MOVK_I32: w->s[dst] = imm; break;
    case S_CMOVK_I32: w->s[dst] = w->scc ? (uint32_t)imm : a; break;
    case S_CMPK_EQ_I32 ... S_CMPK_LE_U32:
        w->scc = scalar_compare(op - S_CMPK_EQ_I32, a,
                                op >= S_CMPK_EQ_U32 ? (uint16_t)imm : imm);
        break;
    case S_ADDK_I32: return sop2(w, S_ADD_I32, dst, a, imm);
    case S_MULK_I32: w->s[dst] = a * imm; break;
    case S_CALL_B64:
        set_s64(w, dst, w->pc);
        w->pc += imm * 4;
        break;
    case S_GETREG_B32: case S_SETREG_B32: case S_SETREG_IMM32_B32: {
        unsigned shift = extract32(imm, 6, 5), size = extract32(imm, 11, 5) + 1;
        if (shift + size > 32) {
            return false;
        }
        unsigned reg = imm & 63;
        if (op == S_GETREG_B32) {
            uint32_t value;
            switch (reg) {
            case 1: value = w->mode; break;
            case 4: value = s->wave_id; break;
            case 6: value = DIV_ROUND_UP(s->dispatch.lds_bytes, 512) << 12; break;
            case 7: case 20: value = 0; break;
            case 15: /* SH_MEM_BASES */
                value = (AEMU_MI_PRIVATE_BASE >> 32) | (AEMU_MI_LDS_BASE >> 48);
                break;
            default: return false;
            }
            w->s[dst] = extract32(value, shift, size);
        } else {
            if (reg != 1 || (op == S_SETREG_IMM32_B32 && !fetch(s, w, &a))) {
                return false;
            }
            set_mode(w, deposit32(w->mode, shift, size, a));
        }
        break;
    }
    default: return false;
    }
    return true;
}

static bool scalar_alu(MI300X *s, Wave *w, uint32_t lo)
{
    unsigned dst = extract32(lo, 16, 7);
    if (lo >> 23 == 0x17f) {
        return sopp(s, w, dst, lo);
    }
    if (lo >> 28 == 0xb && lo >> 23 < 0x17d) {
        return sopk(s, w, extract32(lo, 23, 5), dst, lo);
    }
    unsigned src0 = lo & 255, src1 = (lo >> 8) & 255;
    bool unary = lo >> 23 == 0x17d;
    uint32_t literal = 0;
    if ((src0 == 255 || (!unary && src1 == 255)) && !fetch(s, w, &literal)) {
        return false;
    }
    if (unary) {
        return sop1(w, src1, dst, src0, literal);
    }
    unsigned op = extract32(lo, 23, 7);
    bool pair = op == 0x7e || (op >= S_CSELECT_B32 && op <= S_BFM_B64 && (op & 1)) ||
                op == S_BFE_U64 || op == S_BFE_I64;
    uint64_t x = scalar(w, src0, pair ? 64 : 32, literal);
    uint64_t y = scalar(w, src1, pair ? 64 : 32, literal);
    if (lo >> 23 == 0x17e) {
        if (dst <= S_CMP_LE_U32) {
            w->scc = scalar_compare(dst, x, y);
        } else if (dst <= S_BITCMP1_B64) {
            unsigned bit = y & (dst < S_BITCMP0_B64 ? 31 : 63);
            w->scc = ((x >> bit) & 1) == (dst & 1);
        } else if (dst == S_CMP_EQ_U64 || dst == S_CMP_LG_U64) {
            w->scc = (x == y) ^ (dst & 1);
        } else {
            return false;
        }
        return true;
    }
    return sop2(w, op, dst, x, y);
}
