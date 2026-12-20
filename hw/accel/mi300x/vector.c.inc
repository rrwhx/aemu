/* Compact VOP1/2/C and VOP3 share the same execution path. A decoded
 * source denotes an SGPR, inline constant, literal or lane register. */
typedef struct Valu {
    unsigned op, dst, src[3], sdst;
    unsigned neg, abs, sel, omod;
    bool clamp;
    uint32_t literal, dpp, sdwa;
} Valu;

static bool has_carry(unsigned op)
{
    return (op >= V_ADD_CO_U32 && op <= V_SUBBREV_CO_U32) ||
           op == V_MAD_U64_U32 || op == V_MAD_I64_I32 ||
           op == V_DIV_SCALE_F32 || op == V_DIV_SCALE_F64;
}

static unsigned vector_width(unsigned op)
{
    if (op < 0x100) {
        if (op < 32) {
            return op < 18 ? 32 : op < 20 ? 64 : 16;
        }
        return (op & 0x60) == 0x60 ? 64 : (op & 0x60) == 0x20 ? 16 : 32;
    }
    switch (op) {
    case V_ADD_F16 ... V_LDEXP_F16: case V_CVT_F32_F16:
    case V_CVT_F16_U16 ... V_COS_F16: case V_ADD_I16: case V_SUB_I16:
    case V_MIN3_F16 ... V_MED3_U16:
    case V_MAD_F16 ... V_DIV_FIXUP_F16: case V_PACK_B32_F16: return 16;
    case V_FMAC_F64: case V_CVT_I32_F64: case V_CVT_U32_F64: case V_CVT_F32_F64:
    case V_TRUNC_F64 ... V_FLOOR_F64: case V_RCP_F64: case V_RSQ_F64: case V_SQRT_F64:
    case V_FREXP_EXP_I32_F64 ... V_FRACT_F64: case V_FMA_F64: case V_MOV_B64:
    case V_ADD_F64 ... V_LDEXP_F64: case V_LSHLREV_B64 ... V_ASHRREV_I64:
    case V_LSHL_ADD_U64: case V_DIV_FIXUP_F64: case V_DIV_FMAS_F64: case V_DIV_SCALE_F64:
        return 64;
    default: return 32;
    }
}

static uint64_t modify_src(uint64_t data, unsigned width, bool absolute, bool neg)
{
    uint64_t sign = UINT64_C(1) << (width - 1);
    if (absolute) {
        data &= ~sign;
    }
    return neg ? data ^ sign : data;
}

static uint32_t sdwa_extract(uint32_t x, unsigned sel)
{
    unsigned unit = sel & 7;
    if (unit >= 6) {
        return x;
    }
    unsigned width = unit < 4 ? 8 : 16;
    return bit_field(x, unit * width, width, 32, sel & 8);
}

static uint32_t sdwa_insert(uint32_t dst, uint32_t value, unsigned sel)
{
    unsigned unit = sel & 7;
    if (unit >= 6) {
        return value;
    }
    unsigned width = unit < 4 ? 8 : 16, shift = (unit * width) & 31;
    switch ((sel >> 3) & 3) {
    case 0: return extract32(value, 0, width) << shift;
    case 1: return (uint32_t)sextract32(value, 0, width) << shift;
    default: return deposit32(dst, shift, width, value);
    }
}

static int dpp_source(unsigned lane, unsigned ctrl)
{
    int col = lane & 15, row = lane & ~15;
    int n = ctrl & 15;
    switch (ctrl) {
    case 0 ... 255: return (lane & ~3) | ((ctrl >> (2 * (lane & 3))) & 3);
    case 0x101 ... 0x10f: return col + n < 16 ? row + col + n : -1;
    case 0x111 ... 0x11f: return col >= n ? row + col - n : -1;
    case 0x121 ... 0x12f: return row + ((col - n) & 15);
    case 0x130: return lane < 63 ? (int)lane + 1 : -1;
    case 0x134: return (lane + 1) & 63;
    case 0x138: return (int)lane - 1;
    case 0x13c: return (lane - 1) & 63;
    case 0x140: return lane ^ 15;
    case 0x141: return lane ^ 7;
    case 0x142: return row - 1;
    case 0x143: return lane < 32 ? -1 : 31;
    default: return -2;
    }
}

static unsigned fp_class(uint64_t x, unsigned bits)
{
    unsigned frac = bits == 16 ? 10 : bits == 32 ? 23 : 52;
    unsigned index = bits - 1;
    unsigned exp = extract64(x, frac, index - frac);
    unsigned max_exp = (1u << (index - frac)) - 1;
    bool sign = (x >> index) & 1;
    uint64_t m = extract64(x, 0, frac);
    if (exp == max_exp) {
        return m ? m >> (frac - 1) : sign ? 2 : 9;
    }
    return exp ? (sign ? 3 : 8) : m ? (sign ? 4 : 7) : (sign ? 5 : 6);
}

static bool compare_lane(Wave *w, unsigned op, unsigned width, uint64_t a, uint64_t b)
{
    unsigned condition = op & 15;
    if (op < 32) {
        return (b >> fp_class(a, width)) & 1;
    }
    if (op >= 0xa0) {
        a = extract64(a, 0, width);
        b = extract64(b, 0, width);
        if (!(condition & 8)) {
            a ^= UINT64_C(1) << (width - 1);
            b ^= UINT64_C(1) << (width - 1);
        }
        return condition & (a < b ? 1 : a == b ? 2 : 4);
    }
    FloatRelation r = width == 16 ? float16_compare_quiet(a, b, &w->fp64) :
                      width == 64 ? float64_compare_quiet(a, b, &w->fp64) :
                                    float32_compare_quiet(a, b, &w->fp32);
    if (condition >= 8) {
        condition = 15 - condition;
        return r == float_relation_unordered ||
               !(condition & (1u << (r + 1)));
    }
    return r != float_relation_unordered && (condition & (1u << (r + 1)));
}

static uint32_t permute_bytes(uint32_t a, uint32_t b, uint32_t c)
{
    uint64_t data = mi_pair(b, a);
    uint32_t out = 0;
    for (unsigned i = 0; i < 32; i += 8) {
        unsigned sel = (c >> i) & 255;
        uint8_t value = sel < 8 ? data >> (sel * 8) :
                        sel < 12 ? -((data >> (16 * (sel - 8) + 15)) & 1) :
                        sel == 12 ? 0 : 255;
        out |= (uint32_t)value << i;
    }
    return out;
}

static uint32_t integer_dot(unsigned width, bool sign, uint32_t a, uint32_t b, uint32_t c)
{
    for (unsigned i = 0; i < 32; i += width) {
        c += bit_field(a, i, width, 32, sign) * bit_field(b, i, width, 32, sign);
    }
    return c;
}

static float f32_value(uint32_t word)
{
    float value;
    memcpy(&value, &word, sizeof(word));
    return value;
}

static uint32_t f32_word(float value)
{
    uint32_t word;
    memcpy(&word, &value, sizeof(word));
    return word;
}

static double f64_value(uint64_t word)
{
    double value;
    memcpy(&value, &word, sizeof(word));
    return value;
}

static uint64_t f64_word(double value)
{
    uint64_t word;
    memcpy(&word, &value, sizeof(word));
    return word;
}

static uint32_t special_function(unsigned op, uint32_t arg)
{
    float x = f32_value(arg);
    switch (op) {
    case V_EXP_F32: case V_EXP_F16: return f32_word(exp2f(x));
    case V_LOG_F32: case V_LOG_F16: return f32_word(log2f(x));
    case V_SIN_F32: case V_SIN_F16: return f32_word(sinf((float)(2 * M_PI) * x));
    default: return f32_word(cosf((float)(2 * M_PI) * x));
    }
}

static uint64_t output_modifier(Wave *w, uint64_t value, unsigned bits, unsigned omod, bool clamp)
{
    int scale = omod == 3 ? -1 : (int)omod;
    if (bits == 64) {
        if (scale) {
            value = float64_scalbn(value, scale, &w->fp64);
        }
        if (clamp) {
            value = float64_maxnum(value, float64_zero, &w->fp64);
            value = float64_minnum(value, float64_one, &w->fp64);
        }
    } else if (bits == 32) {
        if (scale) {
            value = float32_scalbn(value, scale, &w->fp32);
        }
        if (clamp) {
            value = float32_maxnum(value, float32_zero, &w->fp32);
            value = float32_minnum(value, float32_one, &w->fp32);
        }
    } else {
        if (scale) {
            value = float16_scalbn(value, scale, &w->fp64);
        }
        if (clamp) {
            value = float16_maxnum(value, float16_zero, &w->fp64);
            value = float16_minnum(value, float16_one, &w->fp64);
        }
    }
    return value;
}

static unsigned fp_result_width(unsigned op)
{
    switch (op) {
    case V_ADD_F16 ... V_MADAK_F16: case V_MIN_F16: case V_MAX_F16:
    case V_LDEXP_F16: case V_CVT_F16_F32: case V_CVT_F16_U16: case V_CVT_F16_I16:
    case V_RCP_F16 ... V_COS_F16: case V_FMA_F16: case V_MAD_F16: return 16;
    case V_ADD_F64 ... V_LDEXP_F64: case V_CVT_F64_I32: case V_CVT_F64_U32:
    case V_CVT_F64_F32: case V_TRUNC_F64 ... V_FLOOR_F64: case V_RCP_F64:
    case V_RSQ_F64: case V_SQRT_F64: case V_FMA_F64: case V_FMAC_F64: return 64;
    case V_ADD_F32 ... V_SUBREV_F32: case V_MUL_F32: case V_MIN_F32: case V_MAX_F32:
    case V_FMAC_F32: case V_FMA_F32: case V_FMAAK_F32: case V_FMAMK_F32:
    case V_CVT_F32_I32: case V_CVT_F32_U32: case V_CVT_F32_F16: case V_CVT_F32_F64:
    case V_FRACT_F32 ... V_RSQ_F32: case V_SQRT_F32: case V_SIN_F32: case V_COS_F32:
    case V_DOT2_F32_F16: case V_DOT2C_F32_F16: case V_LDEXP_F32: return 32;
    default: return 0;
    }
}

static bool compute_lane(Wave *w, const Valu *v, unsigned lane, uint64_t in[3],
                         uint64_t *result, bool *wide, bool *carry)
{
    uint32_t a = in[0], b = in[1], c = in[2], dst = w->v[v->dst][lane];
    uint64_t x = in[0], y = in[1], z = in[2], value;
    unsigned op = v->op;
    bool cin = (z >> lane) & 1;
    float_status *f = &w->fp32, *d = &w->fp64;

    switch (op) {
    case V_MOV_B32: case V_ACCVGPR_READ: case V_ACCVGPR_WRITE:
    case V_ACCVGPR_MOV_B32: value = a; break;
    case V_MOV_B64: value = x; *wide = true; break;
    case V_CNDMASK_B32: value = cin ? b : a; break;
    case V_SWAP_B32:
        if (v->src[0] < VGPR) {
            return false;
        }
        w->v[v->src[0] - VGPR][lane] = dst;
        value = a;
        break;
    case V_ADD_CO_U32: case V_ADDC_CO_U32:
        value = (uint64_t)a + b + (op == V_ADDC_CO_U32 && cin);
        *carry = value >> 32;
        break;
    case V_SUB_CO_U32: case V_SUBB_CO_U32:
        value = (uint64_t)a - b - (op == V_SUBB_CO_U32 && cin);
        *carry = value >> 32;
        break;
    case V_SUBREV_CO_U32: case V_SUBBREV_CO_U32:
        value = (uint64_t)b - a - (op == V_SUBBREV_CO_U32 && cin);
        *carry = value >> 32;
        break;
    case V_ADD_U32: case V_ADD_I32: value = a + b; break;
    case V_SUB_U32: case V_SUB_I32: value = a - b; break;
    case V_SUBREV_U32: value = b - a; break;
    case V_ADD_U16: case V_ADD_I16: value = (uint16_t)(a + b); break;
    case V_SUB_U16: case V_SUB_I16: value = (uint16_t)(a - b); break;
    case V_SUBREV_U16: value = (uint16_t)(b - a); break;
    case V_MUL_LO_U16: value = (uint16_t)(a * b); break;
    case V_MUL_LO_U32: value = a * b; break;
    case V_MUL_HI_U32: value = ((uint64_t)a * b) >> 32; break;
    case V_MUL_HI_I32: value = ((int64_t)(int32_t)a * (int32_t)b) >> 32; break;
    case V_MUL_I32_I24: case V_MUL_HI_I32_I24: case V_MAD_I32_I24:
        value = (int64_t)sextract32(a, 0, 24) * sextract32(b, 0, 24);
        value = op == V_MUL_HI_I32_I24 ? value >> 32 : value + (op == V_MAD_I32_I24 ? c : 0);
        break;
    case V_MUL_U32_U24: case V_MUL_HI_U32_U24: case V_MAD_U32_U24:
        value = (uint64_t)(a & 0xffffff) * (b & 0xffffff);
        value = op == V_MUL_HI_U32_U24 ? value >> 32 : value + (op == V_MAD_U32_U24 ? c : 0);
        break;
    case V_MAD_U64_U32: case V_MAD_I64_I32:
        value = op == V_MAD_U64_U32 ? (uint64_t)a * b : (uint64_t)((int64_t)(int32_t)a * (int32_t)b);
        *carry = op == V_MAD_U64_U32 ? value + z < value :
                 (~(value ^ z) & (value ^ (value + z))) >> 63;
        *wide = true;
        value += z;
        break;
    case V_MAD_U32_U16: value = (a & 65535) * (b & 65535) + c; break;
    case V_MAD_I32_I16: value = (int16_t)a * (int16_t)b + c; break;
    case V_MAD_U16: case V_MAD_I16: value = (uint16_t)(a * b + c); break;
    case V_MBCNT_LO_U32_B32:
        value = b + ctpop32(a & ((UINT64_C(1) << lane) - 1));
        break;
    case V_MBCNT_HI_U32_B32:
        value = b + (lane >= 32 ? ctpop32(a & ((1u << (lane - 32)) - 1)) : 0);
        break;
    case V_BCNT_U32_B32: value = b + ctpop32(a); break;
    case V_FFBH_I32:
        if ((int32_t)a < 0) {
            a = ~a;
        }
        /* fall through */
    case V_FFBH_U32: value = a ? clz32(a) : -1; break;
    case V_FFBL_B32: value = a ? ctz32(a) : -1; break;
    case V_BFREV_B32: value = revbit32(a); break;
    case V_NOT_B32: value = ~a; break;
    case V_OR_B32: value = a | b; break;
    case V_AND_B32: value = a & b; break;
    case V_XOR_B32: value = a ^ b; break;
    case V_XNOR_B32: value = ~(a ^ b); break;
    case V_OR3_B32: value = a | b | c; break;
    case V_AND_OR_B32: value = (a & b) | c; break;
    case V_XAD_U32: value = (a ^ b) + c; break;
    case V_ADD3_U32: value = a + b + c; break;
    case V_LSHL_ADD_U32: value = (a << (b & 31)) + c; break;
    case V_LSHL_ADD_U64: value = (x << (b & 63)) + z; *wide = true; break;
    case V_ADD_LSHL_U32: value = (a + b) << (c & 31); break;
    case V_LSHL_OR_B32: value = (a << (b & 31)) | c; break;
    case V_LSHLREV_B16: value = (uint16_t)(b << (a & 15)); break;
    case V_LSHRREV_B16: value = (uint16_t)b >> (a & 15); break;
    case V_ASHRREV_I16: value = (uint16_t)((int16_t)b >> (a & 15)); break;
    case V_LSHLREV_B32: value = b << (a & 31); break;
    case V_LSHRREV_B32: value = b >> (a & 31); break;
    case V_ASHRREV_I32: value = (int32_t)b >> (a & 31); break;
    case V_LSHLREV_B64: value = y << (a & 63); *wide = true; break;
    case V_LSHRREV_B64: value = y >> (a & 63); *wide = true; break;
    case V_ASHRREV_I64: value = (int64_t)y >> (a & 63); *wide = true; break;
    case V_BFM_B32: value = ((1u << (a & 31)) - 1) << (b & 31); break;
    case V_BFE_I32: case V_BFE_U32: value = bit_field(a, b, c & 31, 32, op == V_BFE_I32); break;
    case V_BFI_B32: value = (a & b) | (~a & c); break;
    case V_ALIGNBIT_B32: value = mi_pair(b, a) >> (c & 31); break;
    case V_ALIGNBYTE_B32: value = mi_pair(b, a) >> ((c & 7) * 8); break;
    case V_PERM_B32: value = permute_bytes(a, b, c); break;
    case V_MIN_I32: value = MIN((int32_t)a, (int32_t)b); break;
    case V_MAX_I32: value = MAX((int32_t)a, (int32_t)b); break;
    case V_MIN_U32: value = MIN(a, b); break;
    case V_MAX_U32: value = MAX(a, b); break;
    case V_MIN_I16: value = (uint16_t)MIN((int16_t)a, (int16_t)b); break;
    case V_MAX_I16: value = (uint16_t)MAX((int16_t)a, (int16_t)b); break;
    case V_MIN_U16: value = MIN((uint16_t)a, (uint16_t)b); break;
    case V_MAX_U16: value = MAX((uint16_t)a, (uint16_t)b); break;
    case V_MIN3_F32 ... V_MED3_U32: case V_MIN3_F16 ... V_MED3_U16: {
        bool half = op >= V_MIN3_F16;
        unsigned kind = op - (half ? V_MIN3_F16 : V_MIN3_F32);
        unsigned select = kind / 3;
        if (kind % 3 == 0) {
            if (half) {
                uint16_t lo = float16_minnum(a, b, d), hi = float16_maxnum(a, b, d);
                value = !select ? float16_minnum(lo, c, d) : select == 1 ?
                        float16_maxnum(hi, c, d) : float16_maxnum(lo, float16_minnum(hi, c, d), d);
            } else {
                uint32_t lo = float32_minnum(a, b, f), hi = float32_maxnum(a, b, f);
                value = !select ? float32_minnum(lo, c, f) : select == 1 ?
                        float32_maxnum(hi, c, f) : float32_maxnum(lo, float32_minnum(hi, c, f), f);
            }
        } else {
            unsigned sign = kind % 3 == 1 ? (half ? 0x8000 : 0x80000000) : 0;
            uint32_t left = (half ? (uint16_t)a : a) ^ sign;
            uint32_t right = (half ? (uint16_t)b : b) ^ sign;
            uint32_t third = (half ? (uint16_t)c : c) ^ sign;
            uint32_t lo = MIN(left, right), hi = MAX(left, right);
            value = (!select ? MIN(lo, third) : select == 1 ? MAX(hi, third) :
                     MAX(lo, MIN(hi, third))) ^ sign;
        }
        break;
    }
    case V_CVT_PK_I16_I32: case V_CVT_PK_U16_U32: case V_PACK_B32_F16:
        value = (a & 65535) | (b << 16);
        break;
    case V_PK_FMAC_F16:
        value = float16_muladd(a, b, dst, 0, d) |
                ((uint32_t)float16_muladd(a >> 16, b >> 16, dst >> 16, 0, d) << 16);
        break;
    case V_DOT2C_I32_I16: value = integer_dot(16, true, a, b, dst); break;
    case V_DOT4C_I32_I8: value = integer_dot(8, true, a, b, dst); break;
    case V_DOT8C_I32_I4: value = integer_dot(4, true, a, b, dst); break;
    case V_DOT2_I32_I16 ... V_DOT8_U32_U4:
        value = integer_dot(16 >> ((op - V_DOT2_I32_I16) >> 1), !(op & 1), a, b, c);
        break;
    case V_DOT2C_F32_F16: case V_DOT2_F32_F16:
        value = float32_add(float16_dot2(a, b, f), op == V_DOT2C_F32_F16 ? dst : c, f);
        break;
    case V_CVT_I32_F32: value = float32_to_int32_round_to_zero(a, f); break;
    case V_CVT_U32_F32: value = float32_to_uint32_round_to_zero(a, f); break;
    case V_CVT_F32_I32: value = int32_to_float32(a, f); break;
    case V_CVT_F32_U32: value = uint32_to_float32(a, f); break;
    case V_CVT_I32_F64: value = float64_to_int32_round_to_zero(x, d); break;
    case V_CVT_U32_F64: value = float64_to_uint32_round_to_zero(x, d); break;
    case V_CVT_F64_I32: value = int32_to_float64(a, d); *wide = true; break;
    case V_CVT_F64_U32: value = uint32_to_float64(a, d); *wide = true; break;
    case V_CVT_F32_UBYTE0 ... V_CVT_F32_UBYTE3:
        value = uint32_to_float32((a >> ((op - V_CVT_F32_UBYTE0) * 8)) & 255, f);
        break;
    case V_CVT_F16_I16: value = int16_to_float16(a, d); break;
    case V_CVT_F16_U16: value = uint16_to_float16(a, d); break;
    case V_CVT_I16_F16: value = (uint16_t)float16_to_int16_round_to_zero(a, d); break;
    case V_CVT_U16_F16: value = float16_to_uint16_round_to_zero(a, d); break;
    case V_CVT_F32_F16: value = float16_to_float32(a, true, f); break;
    case V_CVT_F16_F32: value = float32_to_float16(a, true, d); break;
    case V_CVT_F32_F64: value = float64_to_float32(x, f); break;
    case V_CVT_F64_F32: value = float32_to_float64(a, f); *wide = true; break;
    case V_CVT_PKRTZ_F16_F32: {
        float_status status = *d;
        set_float_rounding_mode(float_round_to_zero, &status);
        value = float32_to_float16(a, true, &status) |
                ((uint32_t)float32_to_float16(b, true, &status) << 16);
        break;
    }
    case V_CVT_F32_FP8 ... V_CVT_PK_F32_BF8:
        *wide = op >= V_CVT_PK_F32_FP8;
        value = fnuz_decode(a, op & 1);
        if (*wide) {
            value = mi_pair(value, fnuz_decode(a >> 8, op & 1));
        }
        break;
    case V_CVT_PK_FP8_F32: case V_CVT_PK_BF8_F32: {
        bool clip = w->mode & MODE_FP16_OVFL;
        uint16_t bits = fnuz_encode(a, op & 1, clip, false, 0) |
                        (fnuz_encode(b, op & 1, clip, false, 0) << 8);
        value = deposit32(dst, (v->sel & 8) ? 16 : 0, 16, bits);
        break;
    }
    case V_CVT_SR_FP8_F32: case V_CVT_SR_BF8_F32: {
        bool clip = w->mode & MODE_FP16_OVFL;
        uint8_t bits = fnuz_encode(a, op & 1, clip, true, b);
        value = deposit32(dst, (v->sel >> 2) * 8, 8, bits);
        break;
    }
    case V_ADD_F16: value = float16_add(a, b, d); break;
    case V_SUB_F16: value = float16_sub(a, b, d); break;
    case V_SUBREV_F16: value = float16_sub(b, a, d); break;
    case V_MUL_F16: value = float16_mul(a, b, d); break;
    case V_MIN_F16: value = float16_minnum(a, b, d); break;
    case V_MAX_F16: value = float16_maxnum(a, b, d); break;
    case V_MAC_F16: value = float16_muladd(a, b, dst, 0, d); break;
    case V_FMA_F16: case V_MAD_F16: value = float16_muladd(a, b, c, 0, d); break;
    case V_MAD_MIX_F32: case V_MAD_MIXLO_F16: case V_MAD_MIXHI_F16:
        value = float32_muladd(a, b, c, 0, f);
        if (v->clamp) {
            value = output_modifier(w, value, 32, 0, true);
        }
        if (op != V_MAD_MIX_F32) {
            value = deposit32(dst, op == V_MAD_MIXHI_F16 ? 16 : 0, 16,
                              float32_to_float16(value, true, d));
        }
        break;
    case V_MADAK_F16: value = float16_muladd(a, b, v->literal, 0, d); break;
    case V_MADMK_F16: value = float16_muladd(a, v->literal, b, 0, d); break;
    case V_SQRT_F16: value = float16_sqrt(a, d); break;
    case V_LDEXP_F16: value = float16_scalbn(a, (int16_t)b, d); break;
    case V_ADD_F32: value = float32_add(a, b, f); break;
    case V_SUB_F32: value = float32_sub(a, b, f); break;
    case V_SUBREV_F32: value = float32_sub(b, a, f); break;
    case V_MUL_F32: value = float32_mul(a, b, f); break;
    case V_MIN_F32: value = float32_minnum(a, b, f); break;
    case V_MAX_F32: value = float32_maxnum(a, b, f); break;
    case V_FMAC_F32: value = float32_muladd(a, b, dst, 0, f); break;
    case V_DIV_SCALE_F32: case V_DIV_SCALE_F64: {
        *wide = op == V_DIV_SCALE_F64;
        unsigned fraction = *wide ? 52 : 23;
        unsigned exp_bits = *wide ? 11 : 8;
        int den = extract64(y, fraction, exp_bits);
        int num = extract64(z, fraction, exp_bits);
        int shift = *wide ? 128 : 64;
        bool large = den >= (*wide ? 2045 : 253);
        bool tiny = num - den <= (*wide ? -1023 : -127);
        if (*wide ? float64_is_zero(y) || float64_is_zero(z) :
                    float32_is_zero(b) || float32_is_zero(c)) {
            value = *wide ? float64_default_nan(d) : float32_default_nan(f);
            break;
        }
        if (num - den >= (*wide ? 768 : 96) || (large && tiny)) {
            *carry = true;
            shift = x == y ? shift : 0;
        } else if (den) {
            if (large) {
                shift = -shift;
            } else if (tiny) {
                *carry = true;
                shift = x == z ? shift : 0;
            } else if (num > (*wide ? 53 : 23)) {
                shift = 0;
            }
        }
        value = *wide ? float64_scalbn(x, shift, d) : float32_scalbn(a, shift, f);
        break;
    }
    case V_DIV_FMAS_F32: case V_DIV_FMAS_F64: {
        bool scale = (s64(w, SGPR_VCC) >> lane) & 1;
        *wide = op == V_DIV_FMAS_F64;
        value = *wide ? float64_muladd_scalbn(x, y, z, scale ? 64 : 0, 0, d) :
                        float32_muladd_scalbn(a, b, c, scale ? 32 : 0, 0, f);
        break;
    }
    case V_DIV_FIXUP_F32:
        value = float32_is_zero(b) || float32_is_zero(c) ||
                float32_abs(b) >= float32_infinity || float32_abs(c) >= float32_infinity
                ? float32_div(c, b, f) : float32_abs(a) | ((b ^ c) & 0x80000000);
        break;
    case V_DIV_FIXUP_F64:
        value = float64_is_zero(y) || float64_is_zero(z) ||
                float64_abs(y) >= float64_infinity || float64_abs(z) >= float64_infinity
                ? float64_div(z, y, d) : float64_abs(x) | ((y ^ z) & (UINT64_C(1) << 63));
        *wide = true;
        break;
    case V_FMA_F32: value = float32_muladd(a, b, c, 0, f); break;
    case V_FMAAK_F32: value = float32_muladd(a, b, v->literal, 0, f); break;
    case V_FMAMK_F32: value = float32_muladd(a, v->literal, b, 0, f); break;
    case V_RCP_F32: case V_RCP_IFLAG_F32: value = float32_div(float32_one, a, f); break;
    case V_RSQ_F32: value = float32_div(float32_one, float32_sqrt(a, f), f); break;
    case V_SQRT_F32: value = float32_sqrt(a, f); break;
    case V_EXP_F32: case V_LOG_F32: case V_SIN_F32: case V_COS_F32:
        value = special_function(op, a);
        break;
    case V_EXP_F16: case V_LOG_F16: case V_SIN_F16: case V_COS_F16:
        value = float32_to_float16(special_function(op, float16_to_float32(a, true, f)), true, d);
        break;
    case V_RCP_F16: value = float16_div(float16_one, a, d); break;
    case V_RSQ_F16: value = float16_div(float16_one, float16_sqrt(a, d), d); break;
    case V_FREXP_MANT_F32: case V_FREXP_EXP_I32_F32:
    case V_FREXP_MANT_F16: case V_FREXP_EXP_I16_F16: {
        bool half = op == V_FREXP_MANT_F16 || op == V_FREXP_EXP_I16_F16;
        float arg = f32_value(half ? float16_to_float32(a, true, f) : a);
        int exp = 0;
        uint32_t mant = f32_word(isfinite(arg) ? frexpf(arg, &exp) : arg);
        if (op == V_FREXP_EXP_I32_F32 || op == V_FREXP_EXP_I16_F16) {
            value = half ? (uint16_t)exp : (uint32_t)exp;
        } else {
            value = half ? float32_to_float16(mant, true, d) : mant;
        }
        break;
    }
    case V_FREXP_MANT_F64: case V_FREXP_EXP_I32_F64: {
        double arg = f64_value(x);
        int exp = 0;
        uint64_t mant = f64_word(isfinite(arg) ? frexp(arg, &exp) : arg);
        *wide = op == V_FREXP_MANT_F64;
        value = *wide ? mant : (uint32_t)exp;
        break;
    }
    case V_TRUNC_F32: case V_CEIL_F32: case V_RNDNE_F32: case V_FLOOR_F32: case V_FRACT_F32:
    case V_TRUNC_F16: case V_CEIL_F16: case V_RNDNE_F16: case V_FLOOR_F16: case V_FRACT_F16:
    case V_TRUNC_F64: case V_CEIL_F64: case V_RNDNE_F64: case V_FLOOR_F64: case V_FRACT_F64: {
        unsigned width = vector_width(op);
        float_status status = width == 32 ? *f : *d;
        bool fract = op == V_FRACT_F16 || op == V_FRACT_F32 || op == V_FRACT_F64;
        bool trunc = op == V_TRUNC_F16 || op == V_TRUNC_F32 || op == V_TRUNC_F64;
        bool ceil = op == V_CEIL_F16 || op == V_CEIL_F32 || op == V_CEIL_F64;
        bool rne = op == V_RNDNE_F16 || op == V_RNDNE_F32 || op == V_RNDNE_F64;
        set_float_rounding_mode(trunc ? float_round_to_zero : ceil ? float_round_up :
                                rne ? float_round_nearest_even : float_round_down, &status);
        if (width == 64) {
            value = float64_round_to_int(x, &status);
            value = fract ? float64_sub(x, value, d) : value;
            *wide = true;
        } else if (width == 16) {
            value = float16_round_to_int(a, &status);
            value = fract ? float16_sub(a, value, d) : value;
        } else {
            value = float32_round_to_int(a, &status);
            value = fract ? float32_sub(a, value, f) : value;
        }
        break;
    }
    case V_LDEXP_F32: value = float32_scalbn(a, b, f); break;
    case V_ADD_F64: value = float64_add(x, y, d); *wide = true; break;
    case V_MUL_F64: value = float64_mul(x, y, d); *wide = true; break;
    case V_MIN_F64: value = float64_minnum(x, y, d); *wide = true; break;
    case V_MAX_F64: value = float64_maxnum(x, y, d); *wide = true; break;
    case V_FMA_F64: value = float64_muladd(x, y, z, 0, d); *wide = true; break;
    case V_FMAC_F64: value = float64_muladd(x, y, v64(w, v->dst, lane), 0, d); *wide = true; break;
    case V_LDEXP_F64: value = float64_scalbn(x, b, d); *wide = true; break;
    case V_RCP_F64: value = float64_div(float64_one, x, d); *wide = true; break;
    case V_RSQ_F64: value = float64_div(float64_one, float64_sqrt(x, d), d); *wide = true; break;
    case V_SQRT_F64: value = float64_sqrt(x, d); *wide = true; break;
    default: return false;
    }
    unsigned bits = fp_result_width(op);
    if (bits && (v->omod || v->clamp)) {
        value = output_modifier(w, value, bits, v->omod, v->clamp);
    }
    *result = value;
    return true;
}

static bool vector_execute(Wave *w, Valu *v)
{
    unsigned op = v->op, width = vector_width(op);
    uint64_t mask = s64(w, SGPR_EXEC);
    bool compare = op < 0x100;
    bool carry_out = has_carry(op);
    uint64_t flags = 0;
    uint64_t result[LANES];
    bool wide = false;

    if (op == V_NOP || op == V_CLREXCP) {
        return true;
    }
    if (op == V_READLANE_B32 || op == V_READFIRSTLANE_B32) {
        unsigned lane = op == V_READLANE_B32 ? (scalar(w, v->src[1], 32, 0) & 63) :
                        mask ? (unsigned)ctz64(mask) : 0;
        w->s[v->dst & 127] = source(w, v->src[0], lane, 32, v->literal);
        return true;
    }
    if (op == V_WRITELANE_B32) {
        unsigned lane = scalar(w, v->src[1], 32, 0) & 63;
        w->v[v->dst][lane] = scalar(w, v->src[0], 32, v->literal);
        return true;
    }
    if (compare && (op < 0x10 || (op > 0x15 && op < 0x20) || (op >= 0x80 && op < 0xa0))) {
        return false;
    }
    if (op == V_ACCVGPR_MOV_B32 || op == V_ACCVGPR_READ) {
        if (v->src[0] < VGPR) {
            return false;
        }
        v->src[0] += 256;
    }
    if (op == V_ACCVGPR_MOV_B32 || op == V_ACCVGPR_WRITE) {
        v->dst += 256;
    }

    FOR_LANES(lane, mask) {
        unsigned src_lane = lane;
        if (v->dpp) {
            bool enabled = (v->dpp & (1u << (28 + lane / 16))) &&
                           (v->dpp & (1u << (24 + (lane & 3))));
            int from = dpp_source(lane, extract32(v->dpp, 8, 9));
            if (from == -2) {
                return false;
            }
            bool valid = from >= 0 && ((s64(w, SGPR_EXEC) >> from) & 1);
            if (!enabled || (!valid && !(v->dpp & (1 << 19)))) {
                mask &= ~(UINT64_C(1) << lane);
                continue;
            }
            src_lane = valid ? from : LANES;
        }
        uint64_t in[3];
        for (unsigned i = 0; i < 3; i++) {
            unsigned bits = width;
            if (i == 2 && ((has_carry(op) && op != V_DIV_SCALE_F32) || op == V_CNDMASK_B32)) {
                bits = 64;
            }
            unsigned l = i == 0 ? src_lane : lane;
            uint64_t value = l == LANES ? 0 : source(w, v->src[i], l, bits, v->literal);
            if (op >= V_MAD_MIX_F32 && op <= V_MAD_MIXHI_F16) {
                if ((v->omod >> i) & 1) {
                    value >>= 16 * ((v->sel >> i) & 1);
                    value = float16_to_float32(value, true, &w->fp32);
                }
            } else if (v->sdwa && i < 2) {
                value = sdwa_extract(value, v->sdwa >> (16 + i * 8));
            } else if ((v->sel >> i & 1) && (width == 16 || op == V_CVT_PK_F32_FP8 ||
                                             op == V_CVT_PK_F32_BF8)) {
                value >>= 16;
            }
            in[i] = modify_src(value, bits, v->abs & (1 << i), v->neg & (1 << i));
        }
        if (compare) {
            flags |= (uint64_t)compare_lane(w, op, width, in[0], in[1]) << lane;
            continue;
        }
        bool carry = false;
        if (!compute_lane(w, v, lane, in, &result[lane], &wide, &carry)) {
            return false;
        }
        flags |= (uint64_t)carry << lane;
        if (v->sdwa && (op < V_CVT_F32_FP8 || op > V_CVT_PK_F32_BF8)) {
            result[lane] = sdwa_insert(w->v[v->dst][lane], result[lane], v->sdwa >> 8);
        } else if (width == 16 && (v->sel & 8)) {
            result[lane] = deposit32(w->v[v->dst][lane], 16, 16, result[lane]);
        }
    }
    if (compare || carry_out) {
        set_s64(w, v->sdst & 127, flags);
        if (compare) {
            if (op < 0x20 ? op & 1 : op & 0x10) {
                set_s64(w, SGPR_EXEC, flags);
            }
            return true;
        }
    }
    FOR_LANES(lane, mask) {
        if (wide) {
            if (!set_v64(w, v->dst, lane, result[lane])) {
                return false;
            }
        } else {
            w->v[v->dst][lane] = result[lane];
        }
    }
    return true;
}

static bool packed(Wave *w, const Valu *v, uint32_t lo, uint32_t hi)
{
    unsigned op = v->op;
    bool wide = op >= V_PK_FMA_F32 && op <= V_PK_MOV_B32;
    unsigned bits = wide ? 32 : 16;
    if (wide && v->dst == 255) {
        return false;
    }
    FOR_LANES(lane, s64(w, SGPR_EXEC)) {
        uint64_t out = 0;
        for (unsigned i = 0; i < 2; i++) {
            unsigned sel = i ? extract32(hi, 27, 2) | ((lo >> 12) & 4) : (lo >> 11) & 7;
            unsigned neg = i ? lo >> 8 & 7 : hi >> 29;
            if (op == V_PK_MOV_B32) {
                sel = (lo >> 11) & 7;
                neg = 0;
            }
            uint32_t in[3];
            for (unsigned j = 0; j < 3; j++) {
                uint64_t raw = source(w, v->src[j], lane, bits * 2, 0);
                raw >>= bits * ((sel >> j) & 1);
                if (neg & (1 << j)) {
                    raw = op < V_PK_FMA_F16 ? -raw : modify_src(raw, bits, false, true);
                }
                in[j] = extract64(raw, 0, bits);
            }
            uint32_t a = in[0], b = in[1], c = in[2], val;
            float_status *f = wide ? &w->fp32 : &w->fp64;
            switch (op) {
            case V_PK_MAD_I16: case V_PK_MAD_U16: val = a * b + c; break;
            case V_PK_MUL_LO_U16: val = a * b; break;
            case V_PK_ADD_I16: case V_PK_ADD_U16: val = a + b; break;
            case V_PK_SUB_I16: case V_PK_SUB_U16: val = a - b; break;
            case V_PK_LSHLREV_B16: val = b << (a & 15); break;
            case V_PK_LSHRREV_B16: val = b >> (a & 15); break;
            case V_PK_ASHRREV_I16: val = (int16_t)b >> (a & 15); break;
            case V_PK_MIN_I16: val = MIN((int16_t)a, (int16_t)b); break;
            case V_PK_MAX_I16: val = MAX((int16_t)a, (int16_t)b); break;
            case V_PK_MIN_U16: val = MIN(a, b); break;
            case V_PK_MAX_U16: val = MAX(a, b); break;
            case V_PK_MIN_F16: val = float16_minnum(a, b, f); break;
            case V_PK_MAX_F16: val = float16_maxnum(a, b, f); break;
            case V_PK_ADD_F16: val = float16_add(a, b, f); break;
            case V_PK_MUL_F16: val = float16_mul(a, b, f); break;
            case V_PK_FMA_F16: val = float16_muladd(a, b, c, 0, f); break;
            case V_PK_ADD_F32: val = float32_add(a, b, f); break;
            case V_PK_MUL_F32: val = float32_mul(a, b, f); break;
            case V_PK_FMA_F32: val = float32_muladd(a, b, c, 0, f); break;
            case V_PK_MOV_B32: val = i ? b : a; break;
            default: return false;
            }
            if (v->clamp && op >= V_PK_FMA_F16 && op != V_PK_MOV_B32) {
                val = output_modifier(w, val, bits, 0, true);
            }
            out |= extract64(val, 0, bits) << (i * bits);
        }
        if (wide) {
            set_v64(w, v->dst, lane, out);
        } else {
            w->v[v->dst][lane] = out;
        }
    }
    return true;
}

static bool vector_long(Wave *w, uint32_t lo, uint32_t hi)
{
    unsigned op = extract32(lo, 16, 10);
    Valu v = {
        .op = op,
        .dst = lo & 255,
        .src = { hi & 511, extract32(hi, 9, 9), extract32(hi, 18, 9) },
        .sdst = op < 256 ? lo & 127 : extract32(lo, 8, 7),
        .neg = hi >> 29,
        .abs = has_carry(op) ? 0 : extract32(lo, 8, 3),
        .sel = has_carry(op) ? 0 : extract32(lo, 11, 4),
        .omod = extract32(hi, 27, 2),
        .clamp = lo & (1 << 15),
    };
    if (op >= 0x380) {
        if (op == V_ACCVGPR_READ || op == V_ACCVGPR_WRITE) {
            v.sel = v.omod = 0;
        } else if (op >= 0x3be) {
            return matrix(w, op, lo, hi);
        } else if (op >= V_MAD_MIX_F32 && op <= V_MAD_MIXHI_F16) {
            v.omod = extract32(hi, 27, 2) | ((lo >> 12) & 4);
        } else if (op >= V_DOT2_F32_F16 && op <= V_DOT8_U32_U4) {
            v.abs = v.neg = v.omod = v.sel = 0;
        } else {
            return packed(w, &v, lo, hi);
        }
    }
    return vector_execute(w, &v);
}

static bool vector_short(MI300X *s, Wave *w, uint32_t lo)
{
    unsigned op = lo >> 25;
    unsigned dst = extract32(lo, 17, 8);
    op = op == 63 ? 0x140 + extract32(lo, 9, 8) : op == 62 ? dst : op + 0x100;
    unsigned src = lo & 511;
    Valu v = {
        .op = op, .dst = dst,
        .src = { src, VGPR + extract32(lo, 9, 8), SGPR_VCC },
        .sdst = SGPR_VCC,
    };
    if (src == 249 || src == 250) {
        uint32_t ext;
        if (!fetch(s, w, &ext)) {
            return false;
        }
        v.src[0] = VGPR + (ext & 255);
        if (src == 250) {
            v.dpp = ext;
            v.abs = ((ext >> 21) & 1) | ((ext >> 22) & 2);
            v.neg = ((ext >> 20) & 1) | ((ext >> 21) & 2);
        } else {
            v.sdwa = ext;
            v.clamp = ext & (1 << 13);
            v.omod = (ext >> 14) & 3;
            v.abs = ((ext >> 21) & 1) | ((ext >> 28) & 2);
            v.neg = ((ext >> 20) & 1) | ((ext >> 27) & 2);
            if (ext & (1 << 23)) {
                v.src[0] -= VGPR;
            }
            if (ext >> 31) {
                v.src[1] -= VGPR;
            }
            if ((op < 256 || has_carry(op)) && (ext & 0x8000)) {
                v.sdst = extract32(ext, 8, 7);
            }
        }
    } else if (src == 255 || op == V_FMAAK_F32 || op == V_FMAMK_F32 ||
               op == V_MADAK_F16 || op == V_MADMK_F16) {
        if (!fetch(s, w, &v.literal)) {
            return false;
        }
    }
    return vector_execute(w, &v);
}
