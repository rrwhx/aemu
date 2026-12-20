/* Memory accesses finish synchronously. The scalar, vector and DS atomic
 * instructions perform the same indivisible update on one guest element. */
static uint8_t *map_data(MI300X *s, uint64_t addr, unsigned lane, unsigned bytes,
                         unsigned access)
{
    uint32_t offset = addr;
    uint64_t aperture = addr & ~UINT64_C(0xffffffff);

    if (aperture == AEMU_MI_LDS_BASE) {
        if ((uint64_t)offset + bytes <= s->dispatch.lds_bytes) {
            return s->lds + offset;
        }
    } else if (aperture == AEMU_MI_PRIVATE_BASE) {
        unsigned stride = s->dispatch.private_bytes;
        if ((uint64_t)offset + bytes <= stride) {
            return s->scratch + (s->wave_id * LANES + lane) * stride + offset;
        }
    } else {
        return dma(s, addr, bytes, access);
    }
    accel_fail(&s->parent, AEMU_ACCEL_DMA_ERROR, s->insn, addr);
    return NULL;
}

static unsigned atomic_size(unsigned op)
{
    return (op & 32) || (op >= GLOBAL_ATOMIC_ADD_F64 && op <= GLOBAL_ATOMIC_MAX_F64) ? 8 : 4;
}

static bool atomic_update(Wave *w, uint8_t *p, unsigned op,
                          uint64_t a, uint64_t b, uint64_t *old)
{
    if (op > GLOBAL_ATOMIC_DEC_X2 || (op > GLOBAL_ATOMIC_PK_ADD_BF16 &&
                                     op < GLOBAL_ATOMIC_SWAP_X2)) {
        return false;
    }
    unsigned n = atomic_size(op);
    uint64_t x = n == 8 ? ldq_le_p(p) : (uint32_t)ldl_le_p(p);
    uint64_t result;
    if (n == 4) {
        a = (uint32_t)a;
        b = (uint32_t)b;
    }
    uint64_t sign = UINT64_C(1) << (n * 8 - 1);
    switch (op & ~32u) {
    case GLOBAL_ATOMIC_SWAP: result = a; break;
    case GLOBAL_ATOMIC_CMPSWAP: result = b == x ? a : x; break;
    case GLOBAL_ATOMIC_ADD: result = x + a; break;
    case GLOBAL_ATOMIC_SUB: result = x - a; break;
    case GLOBAL_ATOMIC_SMIN: result = (a ^ sign) < (x ^ sign) ? a : x; break;
    case GLOBAL_ATOMIC_SMAX: result = (a ^ sign) > (x ^ sign) ? a : x; break;
    case GLOBAL_ATOMIC_UMIN: result = MIN(a, x); break;
    case GLOBAL_ATOMIC_UMAX: result = MAX(a, x); break;
    case GLOBAL_ATOMIC_AND: result = a & x; break;
    case GLOBAL_ATOMIC_OR: result = a | x; break;
    case GLOBAL_ATOMIC_XOR: result = a ^ x; break;
    case GLOBAL_ATOMIC_INC: result = x >= a ? 0 : x + 1; break;
    case GLOBAL_ATOMIC_DEC: result = !x || x > a ? a : x - 1; break;
    case GLOBAL_ATOMIC_ADD_F32: result = float32_add(a, x, &w->fp32); break;
    case GLOBAL_ATOMIC_ADD_F64: result = float64_add(a, x, &w->fp64); break;
    case GLOBAL_ATOMIC_MIN_F64: result = float64_minnum(a, x, &w->fp64); break;
    case GLOBAL_ATOMIC_MAX_F64: result = float64_maxnum(a, x, &w->fp64); break;
    case GLOBAL_ATOMIC_PK_ADD_F16:
        result = float16_add(a, x, &w->fp64) |
                 ((uint32_t)float16_add(a >> 16, x >> 16, &w->fp64) << 16);
        break;
    case GLOBAL_ATOMIC_PK_ADD_BF16:
        result = bfloat16_add(a, x, &w->fp32) |
                 ((uint32_t)bfloat16_add(a >> 16, x >> 16, &w->fp32) << 16);
        break;
    default: return false;
    }
    *old = x;
    if (n == 8) {
        stq_le_p(p, result);
    } else {
        stl_le_p(p, result);
    }
    return true;
}

/* SDMA TC_OP encodings use the same ordered integer operations as
 * GLOBAL_ATOMIC, with bit 5 for 64 bits and bit 6 for no return. */
bool mi300x_sdma_atomic(uint8_t *p, unsigned tc_op, uint64_t src, uint64_t cmp)
{
    unsigned op = tc_op & 31;
    if (op == 7 || op == 8) {
        op += GLOBAL_ATOMIC_SWAP - 7;
    } else if (op >= 15 && op <= 25) {
        op += GLOBAL_ATOMIC_ADD - 15;
    } else {
        return false;
    }
    uint64_t old;
    return atomic_update(NULL, p, op | (tc_op & 32), src, cmp, &old);
}

static bool scalar_memory(MI300X *s, Wave *w, uint32_t lo, uint32_t hi)
{
    unsigned op = extract32(lo, 18, 8);
    unsigned base = 2 * (lo & 63);
    unsigned reg = extract32(lo, 6, 7);
    bool imm = lo & (1 << 17);
    bool soe = lo & (1 << 14);
    uint32_t off = imm ? sextract32(hi, 0, 21) : 0;
    if (soe || !imm) {
        off += w->s[soe ? hi >> 25 : hi & 127];
    }
    uint64_t addr = s64(w, base);
    bool buffer = op >= 64 ? op < 128 : op & 8;
    if (buffer) {
        addr &= UINT64_C(0xffffffffffff);
    }
    addr = (addr + off) & ~UINT64_C(3);
    if (op >= S_DCACHE_INV && op <= S_DCACHE_WB_VOL) {
        return true;
    }
    if (op == S_MEMTIME || op == S_MEMREALTIME) {
        set_s64(w, reg, machine_clock_read(s->parent.machine));
        return true;
    }
    unsigned n;
    if (op >= S_BUFFER_ATOMIC_SWAP && op <= S_ATOMIC_DEC_X2) {
        op = GLOBAL_ATOMIC_SWAP | (op & 63);
        n = atomic_size(op) / 4;
        bool cmp = (op & ~32) == GLOBAL_ATOMIC_CMPSWAP;
        if (reg + n * (1 + cmp) > 128) {
            return false;
        }
        uint8_t *p = dma(s, addr, n * 4, MI_READ | MI_WRITE);
        uint64_t old;
        if (!p || !atomic_update(w, p, op, s64(w, reg), cmp ? s64(w, reg + n) : 0, &old)) {
            return false;
        }
        if (lo & (1 << 16)) {
            if (n == 2) {
                set_s64(w, reg, old);
            } else {
                w->s[reg] = old;
            }
        }
        return true;
    }
    bool store = op & 16;
    if (op > S_BUFFER_STORE_DWORDX4 || (op & 7) > (store ? 2 : 4)) {
        return false;
    }
    n = 1u << (op & 7);
    if (reg + n > 128) {
        return false;
    }
    uint8_t *p = dma(s, addr, n * 4, store ? MI_WRITE : MI_READ);
    if (!p) {
        return false;
    }
    for (unsigned i = 0; i < n; i++) {
        if (store) {
            stl_le_p(p + i * 4, w->s[reg + i]);
        } else {
            w->s[reg + i] = ldl_le_p(p + i * 4);
        }
    }
    return true;
}

static uint32_t load_element(const uint8_t *p, unsigned bytes, bool sign)
{
    if (bytes == 1) {
        return sign ? (int8_t)*p : *p;
    }
    if (bytes == 2) {
        return sign ? ldsw_le_p(p) : lduw_le_p(p);
    }
    return ldl_le_p(p);
}

/* The unformatted MUBUF opcodes share the FLAT data encoding. */
static bool vector_memory(MI300X *s, Wave *w, uint32_t lo, uint32_t hi, bool buffer)
{
    unsigned op = extract32(lo, 18, 7);
    unsigned addr = hi & 255;
    unsigned data = extract32(hi, 8, 8);
    unsigned dst = buffer ? data : hi >> 24;
    unsigned saddr = extract32(hi, 16, 7);
    unsigned seg = extract32(lo, 14, 2);
    bool ret = lo & (1u << (buffer ? 14 : 16));
    bool data_lds = buffer ? lo & (1 << 16) :
                    op >= GLOBAL_LOAD_LDS_UBYTE && op <= GLOBAL_LOAD_LDS_DWORD;
    if (hi & (1 << 23)) {
        dst += 256;
        data += 256;
    }
    if (buffer && (op == BUFFER_WBL2 || op == BUFFER_INV)) {
        return true;
    }
    if (data_lds && !buffer) {
        op -= GLOBAL_LOAD_LDS_UBYTE - GLOBAL_LOAD_UBYTE;
    }
    if ((!buffer && seg == 3) || (data_lds && op > GLOBAL_LOAD_DWORD)) {
        return false;
    }
    unsigned bytes;
    bool atomic = op >= GLOBAL_ATOMIC_SWAP;
    bool store = op >= GLOBAL_STORE_BYTE && op <= GLOBAL_STORE_DWORDX4;
    bool d16 = op >= GLOBAL_LOAD_UBYTE_D16 && op <= GLOBAL_LOAD_SHORT_D16_HI;
    if (atomic) {
        bytes = atomic_size(op);
    } else if (d16) {
        bytes = op < GLOBAL_LOAD_SHORT_D16 ? 1 : 2;
    } else if (op >= GLOBAL_LOAD_UBYTE && op <= GLOBAL_STORE_DWORDX4) {
        bytes = (op & 4) ? 4 * ((op & 3) + 1) : (op & 2 ? 2 : 1);
    } else {
        return false;
    }
    bool compare = (op & ~32) == GLOBAL_ATOMIC_CMPSWAP;
    unsigned regs = DIV_ROUND_UP(bytes, 4);
    if ((!store && (dst & 255) + regs > 256) ||
        ((store || atomic) && (data & 255) + regs * (1 + compare) > 256)) {
        return false;
    }
    FOR_LANES(lane, s64(w, SGPR_EXEC)) {
        uint64_t address;
        if (buffer) {
            unsigned rsrc = (saddr & 31) * 4;
            unsigned stride = extract32(w->s[rsrc + 1], 16, 14);
            bool index = lo & (1 << 13);
            bool offset = lo & (1 << 12);
            if ((w->s[rsrc + 1] >> 31) || (index && offset && addr == 255)) {
                return false; /* swizzled buffers */
            }
            uint32_t idx = index ? w->v[addr][lane] : 0;
            uint32_t voff = offset ? w->v[addr + index][lane] : 0;
            uint32_t soff = scalar(w, hi >> 24, 32, 0);
            uint64_t base = s64(w, rsrc) & UINT64_C(0xffffffffffff);
            uint64_t bound = w->s[rsrc + 2];
            uint64_t delta = (uint64_t)idx * stride + voff + (lo & 4095);
            if (delta + bytes > bound * (stride ? stride : 1)) {
                if (!store && (!atomic || ret)) {
                    for (unsigned i = 0; i < regs; i++) {
                        w->v[dst + i][lane] = 0;
                    }
                }
                continue;
            }
            address = base + delta + soff;
        } else if (seg == 1) {
            uint32_t off = sextract32(lo, 0, 13);
            if (saddr != 127) {
                off += w->s[saddr];
            }
            if (lo & (1 << 13)) {
                off += w->v[addr][lane];
            }
            address = AEMU_MI_PRIVATE_BASE + off;
        } else if (seg == 2) {
            address = saddr == 127 ? v64(w, addr, lane) :
                      s64(w, saddr) + w->v[addr][lane];
            address += sextract32(lo, 0, 13);
        } else {
            address = v64(w, addr, lane) + (lo & 4095);
        }
        unsigned access = atomic ? MI_READ | MI_WRITE : store ? MI_WRITE : MI_READ;
        uint8_t *p = map_data(s, address, lane, bytes, access);
        if (!p) {
            return false;
        }
        if (atomic) {
            uint64_t a = bytes == 8 ? v64(w, data, lane) : w->v[data][lane];
            uint64_t b = compare ? v64(w, data + regs, lane) : 0;
            uint64_t old;
            if (!atomic_update(w, p, op, a, b, &old)) {
                return false;
            }
            if (ret) {
                w->v[dst][lane] = old;
                if (bytes == 8) {
                    w->v[dst + 1][lane] = old >> 32;
                }
            }
        } else if (store && bytes < 4) {
            uint32_t value = w->v[data][lane] >> (op & 1 ? 16 : 0);
            if (bytes == 1) {
                *p = value;
            } else {
                stw_le_p(p, value);
            }
        } else if (data_lds || bytes < 4) {
            bool sign = d16 ? (op & 2) : (op & 1);
            uint32_t value = load_element(p, bytes, sign);
            if (data_lds) {
                unsigned off = (w->s[SGPR_M0] & 65535) + lane * 4;
                uint8_t *local = map_data(s, AEMU_MI_LDS_BASE + off, lane, 4, MI_WRITE);
                if (!local) {
                    return false;
                }
                stl_le_p(local, value);
            } else if (d16) {
                w->v[dst][lane] = deposit32(w->v[dst][lane], (op & 1) * 16, 16, value);
            } else {
                w->v[dst][lane] = value;
            }
        } else {
            for (unsigned i = 0; i < regs; i++) {
                if (store) {
                    stl_le_p(p + i * 4, w->v[data + i][lane]);
                } else {
                    w->v[dst + i][lane] = ldl_le_p(p + i * 4);
                }
            }
        }
    }
    return true;
}

static unsigned swizzle(unsigned lane, unsigned pattern)
{
    unsigned mask = pattern & 31, shift = (pattern >> 5) & 31;
    if (pattern >= 0xe000) {
        return (lane & (32 | mask)) | ((revbit32(lane & 31) >> 27) >> ctpop32(mask));
    }
    if (pattern >= 0xc000) {
        unsigned rotate = (pattern & 1024) ? -shift : shift;
        return (lane & (32 | mask)) | ((lane + rotate) & 31 & ~mask);
    }
    if (pattern & 0x8000) {
        return (lane & ~3) | ((pattern >> ((lane & 3) * 2)) & 3);
    }
    return (lane & 32) | (((lane & mask) | shift) ^ (pattern >> 10));
}

static bool data_share(MI300X *s, Wave *w, uint32_t lo, uint32_t hi)
{
    unsigned op = extract32(lo, 17, 8);
    unsigned offset = lo & 65535;
    unsigned addr = hi & 255, data = extract32(hi, 8, 8), data1 = extract32(hi, 16, 8);
    unsigned dst = hi >> 24;
    uint64_t exec = s64(w, SGPR_EXEC);
    if (lo & (1 << 16)) {
        return false; /* no GDS */
    }
    if (lo & (1 << 25)) {
        data += 256;
        data1 += 256;
        dst += 256;
    }
    if (op == DS_NOP) {
        return true;
    }
    if (op >= DS_SWIZZLE_B32 && op <= DS_BPERMUTE_B32) {
        uint32_t result[LANES] = {0};
        FOR_LANES(lane, exec) {
            unsigned target = (w->v[addr][lane] + offset) >> 2 & 63;
            if (op == DS_SWIZZLE_B32) {
                target = swizzle(lane, offset);
            }
            if (op == DS_PERMUTE_B32) {
                result[target] = w->v[data][lane];
            } else if ((exec >> target) & 1) {
                result[lane] = w->v[data][target];
            }
        }
        FOR_LANES(lane, exec) {
            w->v[dst][lane] = result[lane];
        }
        return true;
    }

    static const uint8_t atomic_ops[] = {
        GLOBAL_ATOMIC_ADD, GLOBAL_ATOMIC_SUB, 0, GLOBAL_ATOMIC_INC, GLOBAL_ATOMIC_DEC,
        GLOBAL_ATOMIC_SMIN, GLOBAL_ATOMIC_SMAX, GLOBAL_ATOMIC_UMIN, GLOBAL_ATOMIC_UMAX,
        GLOBAL_ATOMIC_AND, GLOBAL_ATOMIC_OR, GLOBAL_ATOMIC_XOR, 0, GLOBAL_ATOMIC_SWAP,
    };
    bool addtid = op == DS_WRITE_ADDTID_B32 || op == DS_READ_ADDTID_B32;
    unsigned kind = op & 63;
    bool dual = kind == DS_READ2_B32 || kind == DS_READ2ST64_B32 ||
                kind == DS_WRITE2_B32 || kind == DS_WRITE2ST64_B32;
    unsigned n = op & 64 ? 8 : 4;
    bool load = false, store = false;
    switch (op) {
    case DS_READ_B32 ... DS_READ2ST64_B32: case DS_READ_B64 ... DS_READ2ST64_B64:
    case DS_READ_ADDTID_B32: load = true; break;
    case DS_WRITE_B32 ... DS_WRITE2ST64_B32: case DS_WRITE_B64 ... DS_WRITE2ST64_B64:
    case DS_WRITE_ADDTID_B32: store = true; break;
    case DS_WRITE_B8: case DS_WRITE_B16: n = op == DS_WRITE_B8 ? 1 : 2; store = true; break;
    case DS_READ_I8 ... DS_READ_U16: n = op < DS_READ_I16 ? 1 : 2; load = true; break;
    case DS_WRITE_B96: case DS_WRITE_B128: n = op == DS_WRITE_B96 ? 12 : 16; store = true; break;
    case DS_READ_B96: case DS_READ_B128: n = op == DS_READ_B96 ? 12 : 16; load = true; break;
    default:
        if (op >= 128 || ((kind & 31) >= ARRAY_SIZE(atomic_ops) &&
                          op != DS_ADD_F32 && op != DS_ADD_RTN_F32 &&
                          op != DS_ADD_F64 && op != DS_ADD_RTN_F64)) {
            return false;
        }
    }
    unsigned registers = DIV_ROUND_UP(n, 4);
    if ((!store && (dst & 255) + registers * (1 + dual) > 256) ||
        (!load && ((data & 255) + registers > 256 ||
                   (dual && (data1 & 255) + registers > 256)))) {
        return false;
    }
    FOR_LANES(lane, exec) {
        unsigned base = addtid ? (w->s[SGPR_M0] & 65535) + lane * 4 : w->v[addr][lane];
        for (unsigned i = 0; i <= dual; i++) {
            unsigned delta = dual ? ((offset >> (8 * i)) & 255) * n * (kind & 1 ? 64 : 1) : offset;
            uint64_t lds = AEMU_MI_LDS_BASE + (uint32_t)(base + delta);
            uint8_t *p = map_data(s, lds, lane, n, MI_READ | MI_WRITE);
            if (!p) {
                return false;
            }
            unsigned reg = i ? data1 : data;
            if (n < 4) {
                if (load) {
                    w->v[dst][lane] = load_element(p, n, op == DS_READ_I8 || op == DS_READ_I16);
                } else if (n == 1) {
                    *p = w->v[reg][lane];
                } else {
                    stw_le_p(p, w->v[reg][lane]);
                }
            } else if (load || store) {
                for (unsigned j = 0; j < registers; j++) {
                    if (load) {
                        w->v[dst + registers * i + j][lane] = ldl_le_p(p + j * 4);
                    } else {
                        stl_le_p(p + j * 4, w->v[reg + j][lane]);
                    }
                }
            } else {
                unsigned code = kind & 31;
                uint64_t a = v64(w, reg, lane);
                uint64_t old = n == 8 ? ldq_le_p(p) : (uint32_t)ldl_le_p(p);
                if (code == DS_RSUB_U32 || code == DS_MSKOR_B32) {
                    uint64_t result = code == DS_RSUB_U32 ? a - old :
                                      (old & ~a) | v64(w, data1, lane);
                    if (n == 8) {
                        stq_le_p(p, result);
                    } else {
                        stl_le_p(p, result);
                    }
                } else {
                    unsigned memop = code < ARRAY_SIZE(atomic_ops) ? atomic_ops[code] :
                                     n == 8 ? GLOBAL_ATOMIC_ADD_F64 : GLOBAL_ATOMIC_ADD_F32;
                    if (n == 8 && code < ARRAY_SIZE(atomic_ops)) {
                        memop += 32;
                    }
                    if (!atomic_update(w, p, memop, a, 0, &old)) {
                        return false;
                    }
                }
                if (kind & 32) {
                    w->v[dst][lane] = old;
                    if (n == 8) {
                        w->v[dst + 1][lane] = old >> 32;
                    }
                }
            }
        }
    }
    return true;
}
