/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "aemu/core.h"
#include "exec/interp-runtime.h"
#include "interp/insns.h"

enum { CODE = 0x1000,
       DATA = 0x2000,
       RAM_SIZE = 0x4000 };

static void check(bool condition, const char* name) {
    if (!condition) {
        fprintf(stderr, "%s failed\n", name);
        exit(1);
    }
}

static void step(AemuCore* core, const char* name, const uint8_t* insn,
                 size_t length, AemuCoreStop stop) {
    check(aemu_core_write_ram(core, CODE, insn, length), name);
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), name);
    AemuCoreResult result = aemu_core_run(core, 1);
    check(result.stop == stop, name);
    if (stop == AEMU_CORE_BUDGET) {
        check(result.pc == CODE + length && result.instructions == 1, name);
    }
}

enum { MOVE,
       INT_ADD,
       INT_SUB,
       INT_AND,
       INT_ANDN,
       INT_OR,
       INT_XOR };

static uint64_t expected(unsigned op, uint64_t left, uint64_t right) {
    switch (op) {
    case MOVE:
        return right;
    case INT_ADD:
        return left + right;
    case INT_SUB:
        return left - right;
    case INT_AND:
        return left & right;
    case INT_ANDN:
        return ~left & right;
    case INT_OR:
        return left | right;
    case INT_XOR:
        return left ^ right;
    default:
        abort();
    }
}

static void seed_registers(CPUArchState* a) {
    static const uint64_t right[] = {5, 1, 31, 63, 64, 127, UINT64_C(0xfffffedc87654327),
                                     UINT64_C(0xfffffedc87654328)};
    for (unsigned i = 0; i < 8; i++) {
        a->vec[18].q[i] = UINT64_C(0x76543210fffffff0) + i % 3;
        a->vec[27].q[i] = right[i];
    }
    a->opmask[1] = UINT64_C(0x9cf15c7355a955a9);
}

static void print_vector(const X86Vector* value, uint32_t mxcsr, const uint64_t* mask) {
    for (unsigned n = 0; n < sizeof(value->b); n++) {
        printf("%02x", value->b[n]);
    }
    for (unsigned n = 0; n < sizeof(mxcsr); n++) {
        printf("%02x", (uint8_t)(mxcsr >> (8 * n)));
    }
    if (mask) {
        for (unsigned n = 0; n < sizeof(*mask); n++) {
            printf("%02x", (uint8_t)(*mask >> (8 * n)));
        }
    }
    putchar('\n');
}

static void registers(AemuCore* core, CPUArchState* a) {
    static const struct {
        const char* name;
        uint8_t insn[6];
        unsigned op, lane;
    } cases[] = {
        {"VMOVDQA32", {0x62, 0x21, 0x7d, 0xc9, 0x6f, 0xfa}, MOVE, 4},
        {"VMOVDQA64", {0x62, 0x21, 0xfd, 0xc9, 0x6f, 0xfa}, MOVE, 8},
        {"VMOVDQU32", {0x62, 0x21, 0x7e, 0xc9, 0x6f, 0xfa}, MOVE, 4},
        {"VMOVDQU64", {0x62, 0x21, 0xfe, 0xc9, 0x6f, 0xfa}, MOVE, 8},
        {"VPADDD", {0x62, 0x01, 0x6d, 0xc1, 0xfe, 0xfb}, INT_ADD, 4},
        {"VPADDQ", {0x62, 0x01, 0xed, 0xc1, 0xd4, 0xfb}, INT_ADD, 8},
        {"VPSUBD", {0x62, 0x01, 0x6d, 0xc1, 0xfa, 0xfb}, INT_SUB, 4},
        {"VPSUBQ", {0x62, 0x01, 0xed, 0xc1, 0xfb, 0xfb}, INT_SUB, 8},
        {"VPANDD", {0x62, 0x01, 0x6d, 0xc1, 0xdb, 0xfb}, INT_AND, 4},
        {"VPANDQ", {0x62, 0x01, 0xed, 0xc1, 0xdb, 0xfb}, INT_AND, 8},
        {"VPANDND", {0x62, 0x01, 0x6d, 0xc1, 0xdf, 0xfb}, INT_ANDN, 4},
        {"VPANDNQ", {0x62, 0x01, 0xed, 0xc1, 0xdf, 0xfb}, INT_ANDN, 8},
        {"VPORD", {0x62, 0x01, 0x6d, 0xc1, 0xeb, 0xfb}, INT_OR, 4},
        {"VPORQ", {0x62, 0x01, 0xed, 0xc1, 0xeb, 0xfb}, INT_OR, 8},
        {"VPXORD", {0x62, 0x01, 0x6d, 0xc1, 0xef, 0xfb}, INT_XOR, 4},
        {"VPXORQ", {0x62, 0x01, 0xed, 0xc1, 0xef, 0xfb}, INT_XOR, 8},
    };
    seed_registers(a);
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        const char* name = cases[i].name;
        unsigned lane = cases[i].lane, op = cases[i].op;
        const X86Vector *dst = &a->vec[31], *left = &a->vec[18], *right = &a->vec[27];
        memset(&a->vec[31], 0xcc, sizeof(X86Vector));
        step(core, name, cases[i].insn, sizeof(cases[i].insn), AEMU_CORE_BUDGET);
        for (unsigned n = 0; n < 64 / lane; n++) {
            bool active = a->opmask[1] & (1u << n);
            if (lane == 4) {
                uint32_t value = op == MOVE ? left->l[n] : expected(op, left->l[n], right->l[n]);
                check(dst->l[n] == (active ? value : 0), name);
            } else {
                uint64_t value = op == MOVE ? left->q[n] : expected(op, left->q[n], right->q[n]);
                check(dst->q[n] == (active ? value : 0), name);
            }
        }
    }
}

static void opmask(AemuCore* core, CPUArchState* a) {
    a->gpr[8] = 0xabba1234;
    a->gpr[R_DI] = DATA;
    static const uint8_t to_mask[] = {0xc4, 0xc1, 0x78, 0x92, 0xc8};
    static const uint8_t between[] = {0xc5, 0xf8, 0x90, 0xe9};
    static const uint8_t store[] = {0xc5, 0xf8, 0x91, 0x2f};
    static const uint8_t load[] = {0xc5, 0xf8, 0x90, 0x1f};
    static const uint8_t from_mask[] = {0xc5, 0x78, 0x93, 0xcb};
    step(core, "KMOVW k1,r8d", to_mask, sizeof(to_mask), AEMU_CORE_BUDGET);
    step(core, "KMOVW k5,k1", between, sizeof(between), AEMU_CORE_BUDGET);
    step(core, "KMOVW [rdi],k5", store, sizeof(store), AEMU_CORE_BUDGET);
    step(core, "KMOVW k3,[rdi]", load, sizeof(load), AEMU_CORE_BUDGET);
    a->gpr[9] = UINT64_MAX;
    step(core, "KMOVW r9d,k3", from_mask, sizeof(from_mask), AEMU_CORE_BUDGET);
    check(a->gpr[9] == 0x1234, "KMOVW zero extension");
}

static void memory(AemuCore* core, CPUArchState* a) {
    const uint32_t element = 7;
    static const uint8_t load[] = {0x62, 0x61, 0x7e, 0xc9, 0x6f, 0x7f, 0x01};
    static const uint8_t broadcast[] = {0x62, 0x61, 0x6d, 0x51, 0xfe, 0x7f, 0x01};
    static const uint8_t store[] = {0x62, 0x61, 0x7e, 0x49, 0x7f, 0x7f, 0x01};

    /* Place element zero at the end of RAM and mask the inaccessible elements. */
    a->gpr[R_DI] = RAM_SIZE - 64 - sizeof(element);
    a->opmask[1] = 1;
    check(aemu_core_write_ram(core, RAM_SIZE - sizeof(element), &element, sizeof(element)), "RAM setup");
    step(core, "VMOVDQU32 masked crossing", load, sizeof(load), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == element && a->vec[31].l[1] == 0, "compressed load displacement");
    a->vec[31].l[0] += 2;
    step(core, "VMOVDQU32 masked store crossing", store, sizeof(store), AEMU_CORE_BUDGET);
    uint32_t saved;
    check(aemu_core_read_ram(core, RAM_SIZE - sizeof(saved), &saved, sizeof(saved)) && saved == 9,
          "compressed store displacement");
    a->gpr[R_DI] = RAM_SIZE - 2 * sizeof(element);
    a->opmask[1] = 4;
    step(core, "VPADDD broadcast", broadcast, sizeof(broadcast), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == 9 && a->vec[31].l[2] == a->vec[18].l[2] + 9, "broadcast and merge mask");

    static const uint8_t widen[] = {0x62, 0x62, 0x7d, 0xc9, 0x31, 0x7f, 0x01};
    static const uint8_t narrow[] = {0x62, 0x62, 0x7e, 0x49, 0x31, 0x7f, 0x01};
    static const uint8_t expand[] = {0x62, 0x62, 0x7d, 0xc9, 0x89, 0x7f, 0x01};
    static const uint8_t compress[] = {0x62, 0x62, 0x7d, 0x49, 0x8b, 0x5f, 0x01};
    a->gpr[R_DI] = RAM_SIZE - 17;
    a->opmask[1] = 1;
    uint8_t byte = 0xe4;
    check(aemu_core_write_ram(core, RAM_SIZE - 1, &byte, sizeof(byte)), "widen setup");
    step(core, "VPMOVZXBD masked crossing", widen, sizeof(widen), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == 0xe4 && a->vec[31].l[1] == 0, "widen one input byte");
    a->vec[31].l[0] = 0x123;
    step(core, "VPMOVDB masked crossing", narrow, sizeof(narrow), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, RAM_SIZE - 1, &byte, sizeof(byte)) && byte == 0x23,
          "narrow one output byte");

    a->gpr[R_DI] = RAM_SIZE - 8;
    a->opmask[1] = 1U << 5;
    check(aemu_core_write_ram(core, RAM_SIZE - 4, &element, sizeof(element)), "expand setup");
    step(core, "VPEXPANDD masked crossing", expand, sizeof(expand), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == 0 && a->vec[31].l[5] == element, "expand packed input");
    step(core, "VPCOMPRESSD masked crossing", compress, sizeof(compress), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, RAM_SIZE - 4, &saved, sizeof(saved)) && saved == a->vec[27].l[5],
          "compress packed output");

    a->gpr[R_DI] = UINT64_C(0x8000000000000000);
    a->opmask[1] = 0;
    step(core, "VPEXPANDD empty mask", expand, sizeof(expand), AEMU_CORE_BUDGET);
    step(core, "VPCOMPRESSD empty mask", compress, sizeof(compress), AEMU_CORE_BUDGET);
    X86Vector zero = {0};
    check(!memcmp(&a->vec[31], &zero, sizeof(zero)), "expand zeroing with empty mask");
}

static void indexed_memory(AemuCore* core, CPUArchState* a) {
    static const uint8_t gather[] = {0x62, 0x22, 0x7d, 0x41, 0x90, 0x7c, 0xb7, 0x01};
    static const uint8_t scatter[] = {0x62, 0x22, 0x7d, 0x41, 0xa0, 0x5c, 0xb7, 0x01};
    const uint32_t before[] = {12, 34}, after[] = {56, 78};
    uint32_t result[2];

    /* The instruction crosses from lane zero in RAM to lane one past RAM. */
    a->gpr[R_DI] = DATA;
    a->vec[30].l[0] = UINT32_MAX;
    a->vec[30].l[1] = (RAM_SIZE - DATA) / 4 - 1;
    a->opmask[1] = 3;
    a->vec[31].l[1] = UINT32_MAX;
    check(aemu_core_write_ram(core, DATA, before, sizeof(before)), "gather restart setup");
    check(aemu_core_write_ram(core, CODE, gather, sizeof(gather)), "gather restart code");
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "gather restart entry");
    AemuCoreResult stop = aemu_core_run(core, 1);
    check((stop.stop == AEMU_CORE_FAULT || stop.stop == AEMU_CORE_EXCEPTION) &&
              !stop.instructions && stop.pc == CODE,
          "gather fault at the pending lane");
    check(a->vec[31].l[0] == before[0] && a->vec[31].l[1] == UINT32_MAX && a->opmask[1] == 2,
          "gather preserves partial progress");
    check(aemu_core_write_ram(core, DATA, after, sizeof(after)), "gather restart data");
    a->vec[30].l[1] = 0;
    step(core, "gather retry", gather, sizeof(gather), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == before[0] && a->vec[31].l[1] == after[1] && a->opmask[1] == 0,
          "gather skips completed lanes on retry");

    a->vec[30].l[1] = (RAM_SIZE - DATA) / 4 - 1;
    a->vec[27].l[0] = before[0];
    a->vec[27].l[1] = before[1];
    a->opmask[1] = 3;
    check(aemu_core_write_ram(core, CODE, scatter, sizeof(scatter)), "scatter restart code");
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "scatter restart entry");
    stop = aemu_core_run(core, 1);
    check((stop.stop == AEMU_CORE_FAULT || stop.stop == AEMU_CORE_EXCEPTION) &&
              !stop.instructions && stop.pc == CODE,
          "scatter fault at the pending lane");
    check(aemu_core_read_ram(core, DATA, result, sizeof(result)) &&
              result[0] == before[0] && result[1] == after[1] && a->opmask[1] == 2,
          "scatter preserves partial progress");
    a->vec[30].l[1] = 0;
    a->vec[27].l[0] = after[0];
    step(core, "scatter retry", scatter, sizeof(scatter), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, DATA, result, sizeof(result)) &&
              !memcmp(result, before, sizeof(result)) && a->opmask[1] == 0,
          "scatter skips completed lanes on retry");
}

static void half_conversion_sae(AemuCore* core, CPUArchState* a) {
    /* The pinned Bochs release does not suppress MXCSR updates for these forms. */
    static const uint8_t to_half[] = {0x62, 0x03, 0x7d, 0x18, 0x1d, 0xdf, 0x00};
    static const uint8_t from_half[] = {0x62, 0x02, 0x7d, 0x18, 0x13, 0xfb};
    a->mxcsr = 0x1f80;
    a->vec[27] = (X86Vector){.l = {0x7f7fffff}};
    step(core, "VCVTPS2PH with SAE", to_half, sizeof(to_half), AEMU_CORE_BUDGET);
    check(a->vec[31].w[0] == 0x7c00 && a->mxcsr == 0x1f80, "half rounding overflow with SAE");
    a->vec[27] = (X86Vector){.w = {0x7c01}};
    step(core, "VCVTPH2PS with SAE", from_half, sizeof(from_half), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == 0x7fc02000 && a->mxcsr == 0x1f80, "half signaling NaN with SAE");
}

static void avx10_2_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t dot_unsigned[] = {0x62, 0x62, 0x6c, 0xc1, 0x51, 0x3f};
    static const uint8_t dot_signed[] = {0x62, 0x02, 0x6f, 0x40, 0x51, 0xfb};
    static const uint8_t dot_half[] = {0x62, 0x02, 0x6c, 0x40, 0x52, 0xfb};
    static const uint8_t pack_half[] = {0x62, 0x02, 0x6d, 0x40, 0x67, 0xfb};
    static const uint8_t pack_memory[] = {0x62, 0x62, 0x6d, 0xc1, 0x67, 0x3f};
    static const uint8_t sad_memory[] = {0x62, 0x63, 0x6e, 0xc1, 0x42, 0x3f, 0x07};

    a->gpr[R_DI] = RAM_SIZE - sizeof(uint32_t);
    a->opmask[1] = 1;
    a->vec[31].l[0] = UINT32_MAX - 1;
    a->vec[18].l[0] = UINT32_MAX;
    uint32_t data = UINT32_MAX;
    check(aemu_core_write_ram(core, a->gpr[R_DI], &data, sizeof(data)), "VNNI byte input");
    step(core, "VPDPBUUDS masked crossing", dot_unsigned, sizeof(dot_unsigned), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == UINT32_MAX && !a->vec[31].l[1],
          "VPDPBUUDS unsigned saturation and masked fault suppression");

    a->vec[31] = (X86Vector){.l = {INT32_MIN + 1}};
    a->vec[18] = (X86Vector){.l = {0x80808080}};
    a->vec[27] = (X86Vector){.l = {0x7f7f7f7f}};
    step(core, "VPDPBSSDS", dot_signed, sizeof(dot_signed), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == (uint32_t)INT32_MIN, "VPDPBSSDS signed saturation");

    a->mxcsr = 0x9fc0;
    a->vec[31] = (X86Vector){0};
    a->vec[18] = (X86Vector){.w = {1}};
    a->vec[27] = (X86Vector){.w = {0x3c00}};
    step(core, "VDPPHPS", dot_half, sizeof(dot_half), AEMU_CORE_BUDGET);
    check(a->vec[31].l[0] == 0x33800000 && a->mxcsr == 0x9fc0, "VDPPHPS half denormal and MXCSR");

    a->mxcsr = 0;
    a->vec[18] = (X86Vector){0};
    a->vec[27] = (X86Vector){.l = {0x7f7fffff}};
    step(core, "VCVT2PS2PHX", pack_half, sizeof(pack_half), AEMU_CORE_BUDGET);
    check(a->vec[31].w[0] == 0x7c00 && a->mxcsr == 0x28, "VCVT2PS2PHX masked exception response");

    a->mxcsr = 0x9f80;
    a->vec[27].l[0] = 0x33800000;
    step(core, "VCVT2PS2PHX with FTZ", pack_half, sizeof(pack_half), AEMU_CORE_BUDGET);
    check(a->vec[31].w[0] == 1 && a->mxcsr == 0x9f80, "VCVT2PS2PHX preserves FP16 denormals");

    a->opmask[1] = 0;
    const uint8_t* const loads[] = {pack_memory, sad_memory};
    const unsigned sizes[] = {sizeof(pack_memory), sizeof(sad_memory)};
    X86Vector before = a->vec[31];
    for (unsigned i = 0; i < ARRAY_SIZE(loads); i++) {
        check(aemu_core_write_ram(core, CODE, loads[i], sizes[i]), "AVX10.2 fault code");
        check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "AVX10.2 fault entry");
        AemuCoreResult result = aemu_core_run(core, 1);
        check((result.stop == AEMU_CORE_FAULT || result.stop == AEMU_CORE_EXCEPTION) &&
                  !result.instructions && result.pc == CODE && !memcmp(&before, &a->vec[31], sizeof(before)),
              "VCVT2PS2PHX and VMPSADBW zero-mask memory faults preserve the destination");
    }
}

static void fp8_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t narrow[] = {0x62, 0x65, 0x7e, 0xc9, 0x18, 0x3f};
    static const uint8_t broadcast[] = {0x62, 0x62, 0x7e, 0xd9, 0x74, 0x3f};
    static const uint8_t pair[] = {0x62, 0x02, 0x6f, 0xc1, 0x74, 0xfb};
    static const uint8_t bias[] = {0x62, 0x05, 0x6c, 0xc1, 0x18, 0xfb};
    static const uint8_t widen[] = {0x62, 0x65, 0x7f, 0xc9, 0x1e, 0x7f, 0x01};

    uint16_t one = 0x3c00;
    a->mxcsr = 0xffc5;
    a->gpr[R_DI] = RAM_SIZE - sizeof(one);
    a->opmask[1] = UINT64_C(1) << 31;
    check(aemu_core_write_ram(core, a->gpr[R_DI], &one, sizeof(one)), "FP8 broadcast input");
    step(core, "VCVTPH2BF8 broadcast", broadcast, sizeof(broadcast), AEMU_CORE_BUDGET);
    X86Vector expected = {0};
    expected.b[31] = 0x3c;
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)), "FP8 broadcast mask and upper clearing");

    a->opmask[1] = 0;
    check(aemu_core_write_ram(core, CODE, narrow, sizeof(narrow)), "FP8 narrow fault code");
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "FP8 narrow fault entry");
    AemuCoreResult result = aemu_core_run(core, 1);
    check((result.stop == AEMU_CORE_FAULT || result.stop == AEMU_CORE_EXCEPTION) &&
              !result.instructions && result.pc == CODE && !memcmp(&a->vec[31], &expected, sizeof(expected)),
          "FP8 narrowing faults on a masked-off invalid memory operand");

    a->gpr[R_DI] = RAM_SIZE - 33;
    a->opmask[1] = 1;
    uint8_t smallest_hf8 = 1;
    check(aemu_core_write_ram(core, RAM_SIZE - 1, &smallest_hf8, 1), "FP8 widen input");
    step(core, "VCVTHF82PH masked crossing", widen, sizeof(widen), AEMU_CORE_BUDGET);
    expected = (X86Vector){.w = {0x1800}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)), "FP8 widening suppresses masked faults");

    a->opmask[1] = UINT64_C(1) << 63;
    a->vec[18].w[31] = one;
    step(core, "VCVT2PH2BF8 mask bit 63", pair, sizeof(pair), AEMU_CORE_BUDGET);
    expected = (X86Vector){0};
    expected.b[63] = 0x3c;
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)), "FP8 pair consumes the complete 64-bit mask");

    a->opmask[1] = 3;
    a->vec[18] = (X86Vector){.w = {0x12ff, 0xab01}};
    a->vec[27] = (X86Vector){.w = {0x0080, 0x23ff}};
    step(core, "VCVTBIASPH2HF8 subnormal rounding", bias, sizeof(bias), AEMU_CORE_BUDGET);
    expected = (X86Vector){.b = {1, 8}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0xffc5,
          "HF8 bias alignment and unchanged MXCSR");
}

static void comx_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t ordered[] = {0x62, 0x81, 0x7e, 0x08, 0x2f, 0xd3};
    static const uint8_t quiet[] = {0x62, 0x81, 0x7e, 0x08, 0x2e, 0xd3};
    static const uint8_t sae[] = {0x62, 0x81, 0x7e, 0x18, 0x2f, 0xd3};
    static const uint8_t long_vector[] = {0x62, 0x81, 0x7e, 0x28, 0x2f, 0xd3};
    static const uint8_t memory_sae[] = {0x62, 0xe1, 0x7e, 0x18, 0x2f, 0x17};

    a->cr[4] |= 1 << 10; /* OSXMMEXCPT */
    a->mxcsr = 0x1f00;
    a->flags = 0x412;
    a->vec[18].l[0] = 0x3f800000;
    a->vec[27].l[0] = 0x7fc00001;
    step(core, "VCOMXSS unmasked invalid", ordered, sizeof(ordered), AEMU_CORE_EXCEPTION);
    AemuCoreException ex;
    check(aemu_core_get_exception(core, &ex), "VCOMXSS exception record");
#ifdef CONFIG_USER_ONLY
    check(ex.source == AEMU_CORE_EXCEPTION_SIGNAL && ex.code == SIGFPE, "VCOMXSS SIGFPE");
#else
    check(ex.source == AEMU_CORE_EXCEPTION_CPU && ex.code == 19, "VCOMXSS #XM");
#endif
    check((a->flags & 0xcd5) == 0x410 && a->mxcsr == 0x1f01,
          "VCOMXSS exception preserves EFLAGS and records MXCSR invalid");

    a->mxcsr = 0x1f00;
    step(core, "VUCOMXSS quiet NaN", quiet, sizeof(quiet), AEMU_CORE_BUDGET);
    check((a->flags & 0xcd5) == 0xc85 && a->mxcsr == 0x1f00,
          "VUCOMXSS unordered flags without invalid");
    a->vec[27].l[0] = 0x7f800001;
    step(core, "VCOMXSS SAE", sae, sizeof(sae), AEMU_CORE_BUDGET);
    check((a->flags & 0xcd5) == 0xc85 && a->mxcsr == 0x1f00,
          "VCOMXSS SAE suppresses invalid");

    step(core, "VCOMXSS reserved LL", long_vector, sizeof(long_vector), AEMU_CORE_EXCEPTION);
    step(core, "VCOMXSS memory SAE", memory_sae, sizeof(memory_sae), AEMU_CORE_EXCEPTION);
    check((a->flags & 0xcd5) == 0xc85 && a->mxcsr == 0x1f00,
          "Invalid VCOMXSS encodings preserve flags and MXCSR");
}

static void movrs_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t load[] = {0x62, 0x65, 0x7f, 0xc9, 0x6f, 0x7f, 0x01};
    static const uint8_t bad_source[] = {0x62, 0x65, 0x7f, 0xc9, 0x6f, 0xff};
    const uint8_t source = 0x92;

    a->gpr[R_DI] = RAM_SIZE - 65;
    a->opmask[1] = 1;
    a->mxcsr = 0x1f80;
    a->flags = 0x8d7;
    check(aemu_core_write_ram(core, RAM_SIZE - 1, &source, 1), "VMOVRSB memory input");
    step(core, "VMOVRSB masked crossing", load, sizeof(load), AEMU_CORE_BUDGET);
    X86Vector expected = {.b = {source}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) &&
              a->mxcsr == 0x1f80 && (a->flags & 0x8d5) == 0x8d5,
          "VMOVRSB scales the displacement and suppresses masked memory faults");

    a->gpr[R_DI]++;
    a->opmask[1] = 0;
    step(core, "VMOVRSB all masked", load, sizeof(load), AEMU_CORE_BUDGET);
    expected = (X86Vector){0};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)),
          "VMOVRSB zero mask suppresses every memory read");
    step(core, "VMOVRSB register source", bad_source, sizeof(bad_source), AEMU_CORE_EXCEPTION);
}

static void saturating_convert_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t half[] = {0x62, 0x05, 0x7c, 0xb9, 0x69, 0xfb};
    static const uint8_t bf16[] = {0x62, 0x05, 0x7f, 0xc9, 0x69, 0xfb};
    static const uint8_t scalar[] = {0x62, 0x15, 0x7f, 0x08, 0x6d, 0xcb};
    static const uint8_t widen[] = {0x62, 0x65, 0x7d, 0xc9, 0x6c, 0x7f, 0x01};
    static const uint8_t narrow[] = {0x62, 0x05, 0xfc, 0x09, 0x6d, 0xfb};

    a->opmask[1] = 3;
    a->mxcsr = 0;
    a->vec[27] = (X86Vector){.w = {0x57f8, 0xba00}}; /* 127.5, -0.75 */
    step(core, "VCVTPH2IBS embedded rounding", half, sizeof(half), AEMU_CORE_BUDGET);
    X86Vector expected = {.w = {127, 255}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && !a->mxcsr,
          "VCVTPH2IBS rounds down with SAE and clears the high byte of each word");

    a->mxcsr = 0x2004;
    a->vec[27] = (X86Vector){.w = {0x3fc0, 0x7f81}}; /* 1.5, SNaN */
    step(core, "VCVTBF162IBS fixed RNE", bf16, sizeof(bf16), AEMU_CORE_BUDGET);
    expected = (X86Vector){.w = {2}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x2004,
          "VCVTBF162IBS ignores MXCSR and converts NaN to zero");

    a->mxcsr = 0x1f80;
    a->vec[27].q[0] = UINT64_C(0xc1e0000000180000); /* INT32_MIN - 0.75 */
    step(core, "VCVTTSD2SIS truncates before range checking", scalar, sizeof(scalar), AEMU_CORE_BUDGET);
    check(a->gpr[9] == UINT32_C(0x80000000) && a->mxcsr == 0x1fa0,
          "VCVTTSD2SIS returns the representable truncated value and sets precision");

    a->mxcsr = 0x1f00;
    a->vec[27].q[0] = UINT64_C(0x41e0000000000000); /* INT32_MAX + 1 */
    step(core, "VCVTTSD2SIS unmasked invalid", scalar, sizeof(scalar), AEMU_CORE_EXCEPTION);
    check(a->gpr[9] == UINT32_C(0x80000000) && a->mxcsr == 0x1f01,
          "VCVTTSD2SIS exception preserves the GPR and records invalid");
    a->mxcsr = 0x1f80;
    step(core, "VCVTTSD2SIS masked invalid", scalar, sizeof(scalar), AEMU_CORE_BUDGET);
    check(a->gpr[9] == INT32_MAX && a->mxcsr == 0x1f81, "VCVTTSD2SIS saturates to INT32_MAX");

    a->gpr[R_DI] = RAM_SIZE - 36;
    a->opmask[1] = 1;
    a->mxcsr = 0x1f80;
    uint32_t source = 0x40600000; /* 3.5 */
    check(aemu_core_write_ram(core, RAM_SIZE - 4, &source, 4), "VCVTTPS2UQQS memory input");
    step(core, "VCVTTPS2UQQS masked crossing", widen, sizeof(widen), AEMU_CORE_BUDGET);
    expected = (X86Vector){.q = {3}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x1fa0,
          "VCVTTPS2UQQS scales disp8 by the input size and suppresses masked faults");

    a->vec[27].q[0] = UINT64_C(0x3ff0000000000000);
    memset(&a->vec[31], 0xcc, sizeof(a->vec[31]));
    step(core, "VCVTTPD2DQS narrow merge", narrow, sizeof(narrow), AEMU_CORE_BUDGET);
    expected = (X86Vector){.l = {1, 0xcccccccc}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)),
          "VCVTTPD2DQS merges within the result width and clears all higher bits");
}

static void minmax_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t pd_mem[] = {0x62, 0x63, 0xed, 0xc1, 0x52, 0x7f, 0x01, 0x04};
    static const uint8_t sh_mem[] = {0x62, 0x63, 0x6c, 0x81, 0x53, 0x7f, 0x01, 0x04};
    static const uint8_t ss_sae[] = {0x62, 0x03, 0x6d, 0x11, 0x53, 0xfb, 0x10};
    static const uint8_t ss[] = {0x62, 0x03, 0x6d, 0x01, 0x53, 0xfb, 0x04};
    static const uint8_t bf16[] = {0x62, 0x63, 0x6f, 0x91, 0x52, 0x7f, 0x01, 0x04};
    const uint64_t one = UINT64_C(0x3ff0000000000000);

    a->opmask[1] = 1;
    a->mxcsr = 0;
    a->gpr[R_DI] = RAM_SIZE - 72;
    a->vec[18] = (X86Vector){.q = {0x4008000000000000}};
    check(aemu_core_write_ram(core, RAM_SIZE - 8, &one, 8), "VMINMAXPD memory input");
    step(core, "VMINMAXPD masked crossing", pd_mem, sizeof(pd_mem), AEMU_CORE_BUDGET);
    X86Vector expected = {.q = {one}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)),
          "VMINMAXPD scales disp8 and reads only the enabled lane");

    a->opmask[1] = 0;
    a->gpr[R_DI] = RAM_SIZE;
    memset(&a->vec[18], 0xa5, sizeof(a->vec[18]));
    step(core, "VMINMAXSH masked invalid address", sh_mem, sizeof(sh_mem), AEMU_CORE_BUDGET);
    expected = (X86Vector){.q = {0xa5a5a5a5a5a50000, 0xa5a5a5a5a5a5a5a5}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)),
          "VMINMAXSH suppresses the load and copies from SRC1 above the low lane");

    a->opmask[1] = 1;
    a->vec[18].l[0] = 0xff800001;
    a->vec[27].l[0] = 0x3f800000;
    step(core, "VMINMAXSS number operation with SAE", ss_sae, sizeof(ss_sae), AEMU_CORE_BUDGET);
    expected.l[0] = 0x3f800000;
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0,
          "VMINMAXSS keeps the numeric operand's sign when SRC1 is NaN");

    a->mxcsr = 0x1e80;
    a->vec[18].l[0] = 1;
    step(core, "VMINMAXSS unmasked denormal exception", ss, sizeof(ss), AEMU_CORE_EXCEPTION);
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x1e82,
          "VMINMAXSS records denormal and preserves the destination on exception");

    a->mxcsr = 0;
    a->gpr[R_DI] = RAM_SIZE - 4;
    a->vec[18].w[0] = 0x8001;
    uint16_t zero = 0;
    check(aemu_core_write_ram(core, RAM_SIZE - 2, &zero, 2), "VMINMAXBF16 broadcast input");
    step(core, "VMINMAXBF16 fixed DAZ", bf16, sizeof(bf16), AEMU_CORE_BUDGET);
    expected = (X86Vector){.w = {0x8000}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0,
          "VMINMAXBF16 flushes the signed subnormal and ignores MXCSR");
}

static void partial_move_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t movd[] = {0x62, 0x61, 0x7e, 0x08, 0x7e, 0x7f, 0x01};
    static const uint8_t movw_store[] = {0x62, 0x65, 0x7e, 0x08, 0x7e, 0x5f, 0x01};
    static const uint8_t movw_reg[] = {0x62, 0x05, 0x7e, 0x08, 0x6e, 0xfb};
    static const uint8_t bad_length[] = {0x62, 0x05, 0x7e, 0x28, 0x6e, 0xfb};
    uint32_t data = 0xfacebeef;

    a->gpr[R_DI] = RAM_SIZE - 8;
    a->mxcsr = 0x1f85;
    check(aemu_core_write_ram(core, RAM_SIZE - 4, &data, 4), "VMOVD final dword");
    step(core, "VMOVD final dword", movd, sizeof(movd), AEMU_CORE_BUDGET);
    X86Vector expected = {.l = {data}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x1f85,
          "VMOVD reads exactly one dword and zero-extends it");

    a->gpr[R_DI] = RAM_SIZE - 4;
    a->vec[27].q[0] = UINT64_C(0xabcddef012348987);
    step(core, "VMOVW final word", movw_store, sizeof(movw_store), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, RAM_SIZE - 4, &data, 4) && data == 0x8987beef,
          "VMOVW writes exactly one word");
    step(core, "VMOVW reserved vector length", bad_length, sizeof(bad_length), AEMU_CORE_EXCEPTION);

    x86_set_feature(a, X86_FEAT_AVX10_2, false);
    step(core, "VMOVW without AVX10.2", movw_reg, sizeof(movw_reg), AEMU_CORE_EXCEPTION);
    x86_set_feature(a, X86_FEAT_AVX10_2, true);
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)),
          "Invalid partial move encodings preserve the destination");
}

static void bf16_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t fma[] = {0x62, 0x06, 0x6c, 0x81, 0xb8, 0xfb};
    static const uint8_t minimum[] = {0x62, 0x05, 0x6d, 0xc1, 0x5d, 0xfb};
    static const uint8_t mul_mem[] = {0x62, 0x65, 0x6d, 0xd1, 0x59, 0x7f, 0x01};
    static const uint8_t comi[] = {0x62, 0x85, 0x7d, 0x08, 0x2f, 0xd3};
    static const uint8_t reserved[] = {0x62, 0x05, 0x6d, 0xd1, 0x5d, 0xfb};

    a->opmask[1] = 1;
    a->mxcsr = 0x6004;
    a->vec[31].w[0] = 0x3080; /* 2^-30 */
    a->vec[18].w[0] = 0x3fc0; /* 1.5 */
    a->vec[27].w[0] = 0x3fae; /* 174 / 128 */
    step(core, "VFMADD231BF16 single rounding", fma, sizeof(fma), AEMU_CORE_BUDGET);
    X86Vector expected = {.w = {0x4003}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x6004,
          "VFMADD231BF16 rounds the fused result directly to BF16 with fixed RNE");

    a->opmask[1] = 3;
    a->vec[18] = (X86Vector){.w = {0x3f80, 0x8002}};
    a->vec[27] = (X86Vector){.w = {0xff81, 0x0003}};
    step(core, "VMINBF16 NaN and DAZ", minimum, sizeof(minimum), AEMU_CORE_BUDGET);
    expected = (X86Vector){.w = {0xff81, 0}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x6004,
          "VMINBF16 forwards a signaling NaN and treats denormals as signed zero");

    a->vec[18] = (X86Vector){.w = {0x0080, 0x8080}};
    a->gpr[R_DI] = RAM_SIZE - 4;
    const uint16_t half = 0x3f00;
    check(aemu_core_write_ram(core, RAM_SIZE - 2, &half, 2), "VMULBF16 broadcast input");
    step(core, "VMULBF16 FTZ with broadcast", mul_mem, sizeof(mul_mem), AEMU_CORE_BUDGET);
    expected = (X86Vector){.w = {0, 0x8000}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x6004,
          "VMULBF16 broadcasts one word and flushes denormal outputs");

    a->flags = 0xcd7;
    step(core, "VCOMISBF16 signaling unordered", comi, sizeof(comi), AEMU_CORE_BUDGET);
    check((a->flags & 0xcd5) == 0x445 && a->mxcsr == 0x6004,
          "VCOMISBF16 sets unordered flags without touching MXCSR");
    step(core, "VMINBF16 reserved EVEX.b", reserved, sizeof(reserved), AEMU_CORE_EXCEPTION);
}

static void bmm_edge_cases(AemuCore* core, CPUArchState* a) {
    static const uint8_t reverse[] = {0x62, 0x66, 0x7c, 0xc9, 0x81, 0x3f};
    static const uint8_t matrix_128[] = {0x62, 0x06, 0x6c, 0, 0x80, 0xfb};
    static const uint8_t matrix_mask[] = {0x62, 0x06, 0x6c, 0x41, 0x80, 0xfb};
    static const uint8_t matrix_broadcast[] = {0x62, 0x66, 0x6c, 0x50, 0x80, 0x3f};
    const uint8_t byte = 0x93;
    check(aemu_core_write_ram(core, RAM_SIZE - 1, &byte, 1), "VBITREV last byte");
    a->gpr[R_DI] = RAM_SIZE - 1;
    a->opmask[1] = 1;
    a->mxcsr = 0x6004;
    step(core, "VBITREV suppresses masked byte faults", reverse, sizeof(reverse), AEMU_CORE_BUDGET);
    X86Vector expected = {.b = {0xc9}};
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)), "VBITREV zero mask bytes");
    a->opmask[1] = 3;
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "restart VBITREV");
    AemuCoreResult fault = aemu_core_run(core, 1);
    check((fault.stop == AEMU_CORE_EXCEPTION || fault.stop == AEMU_CORE_FAULT) &&
              fault.pc == CODE,
          "VBITREV faults on active byte");
    x86_set_feature(a, X86_FEAT_AVX10_BMM, false);
    a->opmask[1] = 0;
    step(core, "VBITREV feature disabled", reverse, sizeof(reverse), AEMU_CORE_EXCEPTION);
    x86_set_feature(a, X86_FEAT_AVX10_BMM, true);
    step(core, "VBMAC rejects VL128", matrix_128, sizeof(matrix_128), AEMU_CORE_EXCEPTION);
    step(core, "VBMAC rejects a writemask", matrix_mask, sizeof(matrix_mask), AEMU_CORE_EXCEPTION);
    step(core, "VBMAC rejects broadcast", matrix_broadcast, sizeof(matrix_broadcast), AEMU_CORE_EXCEPTION);
    check(!memcmp(&a->vec[31], &expected, sizeof(expected)) && a->mxcsr == 0x6004,
          "BMM failures preserve the destination and MXCSR");
}

static void aux2_edge_cases(AemuCore* core, CPUArchState* a) {
    const uint8_t unpack[] = {0x62, 0x63, 0x7c, 0xc9, 0x3d, 0x3f, 0x2c};
    const uint8_t unpack_reg[] = {0x62, 0x03, 0x7c, 0x48, 0x3d, 0xfb, 0xef};
    const uint8_t narrow[] = {0x62, 0xe2, 0x7e, 0x49, 0x41, 0x17};
    const uint8_t narrow_zero[] = {0x62, 0xe2, 0x7e, 0xc9, 0x41, 0x17};
    const uint8_t fp32_to_fp8[] = {0x62, 0x65, 0x7e, 0xc9, 0x39, 0x3f};
    const uint8_t fp8_to_fp32[] = {0x62, 0x65, 0xfc, 0xc9, 0x36, 0x3f};
    const uint8_t fp8_to_fp6_mask[] = {0x62, 0x85, 0xfe, 0x49, 0x3e, 0xd7};
    const uint8_t fp8_to_fp6_mem[] = {0x62, 0xe5, 0xfe, 0x48, 0x3e, 0x17};
    const uint8_t fp6_to_fp8_mem[] = {0x62, 0x65, 0xfd, 0x48, 0x37, 0x3f};
    a->opmask[1] = 0;
    a->gpr[R_DI] = RAM_SIZE - 1;
    step(core, "VPMOVSSDB suppresses all masked writes", narrow, sizeof(narrow), AEMU_CORE_BUDGET);
    step(core, "VPMOVSSDB rejects memory zeroing", narrow_zero, sizeof(narrow_zero), AEMU_CORE_EXCEPTION);
    check(aemu_core_write_ram(core, CODE, unpack, sizeof(unpack)), "write VUNPACKB");
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "start VUNPACKB");
    AemuCoreResult fault = aemu_core_run(core, 1);
    check((fault.stop == AEMU_CORE_EXCEPTION || fault.stop == AEMU_CORE_FAULT) &&
              fault.pc == CODE,
          "VUNPACKB reads the entire memory source with a zero mask");
    const X86Vector zero = {0};
    step(core, "FP32 to FP8 suppresses masked reads", fp32_to_fp8, sizeof(fp32_to_fp8), AEMU_CORE_BUDGET);
    check(!memcmp(&a->vec[31], &zero, sizeof(zero)), "FP32 to FP8 clears masked lanes and upper bits");
    step(core, "FP8 to FP32 suppresses masked reads", fp8_to_fp32, sizeof(fp8_to_fp32), AEMU_CORE_BUDGET);
    check(!memcmp(&a->vec[31], &zero, sizeof(zero)), "FP8 to FP32 clears masked lanes");
    step(core, "FP8 to FP6 rejects a writemask", fp8_to_fp6_mask, sizeof(fp8_to_fp6_mask), AEMU_CORE_EXCEPTION);
    step(core, "FP8 to FP6 rejects memory", fp8_to_fp6_mem, sizeof(fp8_to_fp6_mem), AEMU_CORE_EXCEPTION);
    step(core, "FP6 to FP8 rejects memory", fp6_to_fp8_mem, sizeof(fp6_to_fp8_mem), AEMU_CORE_EXCEPTION);

    x86_set_feature(a, X86_FEAT_AVX10_V2_AUX, false);
    step(core, "VUNPACKB checks AUX feature", unpack_reg, sizeof(unpack_reg), AEMU_CORE_EXCEPTION);
    x86_set_feature(a, X86_FEAT_AVX10_V2_AUX, true);
    memset(&a->vec[27], 0xff, sizeof(a->vec[27]));
    step(core, "VUNPACKB accepts reserved immediate bits", unpack_reg, sizeof(unpack_reg), AEMU_CORE_BUDGET);
    check(!memcmp(&a->vec[27], &a->vec[31], sizeof(a->vec[27])), "VUNPACKB sign-extends packed data");
}

static void user_register_edges(AemuCore* core, CPUArchState* a) {
    const uint8_t read_fs32[] = {0x66, 0xf3, 0x0f, 0xae, 0xc0};
    const uint8_t write_fs64[] = {0xf3, 0x48, 0x0f, 0xae, 0xd0};
    const uint8_t rdpid[] = {0x66, 0xf3, 0x0f, 0xc7, 0xf8};
    const uint8_t rdtscp[] = {0x0f, 0x01, 0xf9};
    uint64_t original_flags = a->flags;
    uint64_t original_fs = a->fs_base;
    a->fs_base = UINT64_C(0x123456789abc);
    a->gpr[R_AX] = UINT64_C(1) << 47;
    step(core, "WRFSBASE requires CPUID", write_fs64, sizeof(write_fs64), AEMU_CORE_EXCEPTION);
    x86_set_feature(a, X86_FEAT_FSGSBASE, true);
    step(core, "RDFSBASE requires CR4.FSGSBASE", read_fs32, sizeof(read_fs32), AEMU_CORE_EXCEPTION);
    a->cr[4] |= X86_CR4_FSGSBASE;
    step(core, "WRFSBASE rejects noncanonical addresses", write_fs64, sizeof(write_fs64), AEMU_CORE_EXCEPTION);
    check(a->fs_base == UINT64_C(0x123456789abc), "faulting WRFSBASE preserves the base");
    step(core, "RDFSBASE with 66h still writes 32 bits", read_fs32, sizeof(read_fs32), AEMU_CORE_BUDGET);
    check(a->gpr[R_AX] == 0x56789abc, "RDFSBASE zero-extends 32-bit output");
    step(core, "RDPID requires CPUID", rdpid, sizeof(rdpid), AEMU_CORE_EXCEPTION);
    step(core, "RDTSCP requires CPUID", rdtscp, sizeof(rdtscp), AEMU_CORE_EXCEPTION);

    x86_set_feature(a, X86_FEAT_RDPID, true);
    x86_set_feature(a, X86_FEAT_RDTSCP, true);
    uint16_t cs = a->seg[S_CS].selector;
    a->seg[S_CS].selector |= 3;
    a->cr[4] |= 1U << 2; /* TSD */
    step(core, "RDPID ignores TSD and 66h", rdpid, sizeof(rdpid), AEMU_CORE_BUDGET);
    step(core, "TSD rejects RDTSCP at CPL3", rdtscp, sizeof(rdtscp), AEMU_CORE_EXCEPTION);
    a->seg[S_CS].selector = cs;
    a->cr[4] &= ~(1U << 2);
#ifndef CONFIG_USER_ONLY
    const uint8_t wrmsr[] = {0x0f, 0x30};
    a->gpr[R_CX] = X86_MSR_TSC_AUX;
    a->gpr[R_AX] = 0xfedcba98;
    a->gpr[R_DX] = 0;
    step(core, "write IA32_TSC_AUX", wrmsr, sizeof(wrmsr), AEMU_CORE_BUDGET);
    a->gpr[R_AX] = 0;
    a->gpr[R_DX] = 1;
    step(core, "IA32_TSC_AUX reserves upper bits", wrmsr, sizeof(wrmsr), AEMU_CORE_EXCEPTION);
    check(a->tsc_aux == 0xfedcba98, "faulting WRMSR preserves IA32_TSC_AUX");
    step(core, "RDTSCP reads IA32_TSC_AUX", rdtscp, sizeof(rdtscp), AEMU_CORE_BUDGET);
    check(a->gpr[R_CX] == 0xfedcba98, "RDTSCP zero-extends IA32_TSC_AUX");
#endif
    check(a->flags == original_flags, "FS base and CPU identifier instructions preserve flags");
    a->fs_base = original_fs;
    x86_set_feature(a, X86_FEAT_FSGSBASE, false);
    x86_set_feature(a, X86_FEAT_RDPID, false);
    x86_set_feature(a, X86_FEAT_RDTSCP, false);
    a->cr[4] &= ~X86_CR4_FSGSBASE;
}

static void user_msr_edges(AemuCore* core, CPUArchState* a) {
    const uint8_t read_reg[] = {0xf2, 0x45, 0x0f, 0x38, 0xf8, 0xc8};
    const uint8_t write_reg[] = {0xf3, 0x45, 0x0f, 0x38, 0xf8, 0xc8};
    const uint8_t read_imm[] = {0xc4, 0xc7, 0x7b, 0xf8, 0xc2, 1, 0x1b, 0, 0};
    const uint8_t write_imm[] = {0xc4, 0xc7, 0x7a, 0xf8, 0xc2, 1, 0x1b, 0, 0};
    const uint8_t read_imm_w1[] = {0xc4, 0xc7, 0xfb, 0xf8, 0xc2, 1, 0x1b, 0, 0};
    const uint8_t read_imm_l1[] = {0xc4, 0xc7, 0x7f, 0xf8, 0xc2, 1, 0x1b, 0, 0};
    const uint8_t read_imm_vvvv[] = {0xc4, 0xc7, 0x73, 0xf8, 0xc2, 1, 0x1b, 0, 0};
    const uint8_t read_reg_mem[] = {0xf2, 0x45, 0x0f, 0x38, 0xf8, 0x08};
    uint8_t bitmap[4096] = {
        [X86_MSR_UARCH_MISC_CTL / 8] = 1U << (X86_MSR_UARCH_MISC_CTL % 8),
        [2048 + X86_MSR_UARCH_MISC_CTL / 8] = 1U << (X86_MSR_UARCH_MISC_CTL % 8),
    };
    uint64_t flags = a->flags;

    a->user_msr_ctl = DATA | 1;
    step(core, "URDMSR requires CPUID", read_reg, sizeof(read_reg), AEMU_CORE_EXCEPTION);
    x86_set_feature(a, X86_FEAT_USER_MSR, true);
    a->user_msr_ctl = DATA;
    step(core, "URDMSR requires IA32_USER_MSR_CTL.ENABLE", read_reg, sizeof(read_reg), AEMU_CORE_EXCEPTION);
    step(core, "UWRMSR requires IA32_USER_MSR_CTL.ENABLE", write_imm, sizeof(write_imm), AEMU_CORE_EXCEPTION);
    a->user_msr_ctl = DATA | 1;
    check(aemu_core_write_ram(core, DATA, bitmap, sizeof(bitmap)), "set USER_MSR bitmap");
    a->gpr[8] = 1;
    a->gpr[9] = X86_MSR_UARCH_MISC_CTL;
    step(core, "UWRMSR register form", write_reg, sizeof(write_reg), AEMU_CORE_BUDGET);
    step(core, "URDMSR immediate form", read_imm, sizeof(read_imm), AEMU_CORE_BUDGET);
    check(a->gpr[10] == 1, "URDMSR observes UWRMSR register value");
    a->gpr[10] = 0;
    step(core, "UWRMSR immediate form", write_imm, sizeof(write_imm), AEMU_CORE_BUDGET);
    step(core, "URDMSR register form", read_reg, sizeof(read_reg), AEMU_CORE_BUDGET);
    check(!a->gpr[8], "URDMSR observes UWRMSR immediate value");
    step(core, "USER_MSR VEX rejects W=1", read_imm_w1, sizeof(read_imm_w1), AEMU_CORE_EXCEPTION);
    step(core, "USER_MSR VEX rejects L=1", read_imm_l1, sizeof(read_imm_l1), AEMU_CORE_EXCEPTION);
    step(core, "USER_MSR VEX reserves vvvv", read_imm_vvvv, sizeof(read_imm_vvvv), AEMU_CORE_EXCEPTION);
    step(core, "URDMSR rejects memory ModR/M", read_reg_mem, sizeof(read_reg_mem), AEMU_CORE_EXCEPTION);

#ifdef X86_HAVE_APX
    const uint8_t apx_read_reg[] = {0x62, 0xec, 0x7f, 0x08, 0xf8, 0xe2};
    const uint8_t apx_write_reg[] = {0x62, 0xec, 0x7e, 0x08, 0xf8, 0xe2};
    const uint8_t apx_read_imm[] = {0x62, 0xff, 0x7f, 0x08, 0xf8, 0xc5, 1, 0x1b, 0, 0};
    const uint8_t apx_write_imm[] = {0x62, 0xff, 0x7e, 0x08, 0xf8, 0xc5, 1, 0x1b, 0, 0};
    const uint8_t apx_read_nf[] = {0x62, 0xec, 0x7f, 0x0c, 0xf8, 0xe2};
    bool old_apx = x86_has(a, X86_FEAT_APX);
    uint64_t xcr0 = a->xcr0;
    a->xcr0 &= ~X86_XSTATE_APX;
    step(core, "EVEX URDMSR requires XCR0.APX", apx_read_reg, sizeof(apx_read_reg), AEMU_CORE_EXCEPTION);
    x86_set_feature(a, X86_FEAT_APX, true);
    a->xcr0 |= X86_XSTATE_APX;
    a->gpr[18] = 1;
    a->gpr[20] = X86_MSR_UARCH_MISC_CTL;
    step(core, "EVEX UWRMSR register form", apx_write_reg, sizeof(apx_write_reg), AEMU_CORE_BUDGET);
    step(core, "EVEX URDMSR immediate form", apx_read_imm, sizeof(apx_read_imm), AEMU_CORE_BUDGET);
    check(a->gpr[21] == 1, "EVEX URDMSR observes UWRMSR register value");
    a->gpr[21] = 0;
    step(core, "EVEX UWRMSR immediate form", apx_write_imm, sizeof(apx_write_imm), AEMU_CORE_BUDGET);
    step(core, "EVEX URDMSR register form", apx_read_reg, sizeof(apx_read_reg), AEMU_CORE_BUDGET);
    check(!a->gpr[18], "EVEX URDMSR observes UWRMSR immediate value");
    step(core, "EVEX URDMSR reserves NF", apx_read_nf, sizeof(apx_read_nf), AEMU_CORE_EXCEPTION);
    a->xcr0 = xcr0;
    x86_set_feature(a, X86_FEAT_APX, old_apx);
#endif
    check(a->flags == flags, "USER_MSR preserves flags");
    x86_set_feature(a, X86_FEAT_USER_MSR, false);
    a->user_msr_ctl = 0;
}

static void mpx_edges(AemuCore* core, CPUArchState* a) {
    const uint8_t make[] = {0xf3, 0x0f, 0x1b, 0x40, 0x7f};
    const uint8_t make_addr_prefix[] = {0x67, 0xf3, 0x0f, 0x1b, 0x40, 0x7f};
    const uint8_t make_rip[] = {0xf3, 0x0f, 0x1b, 0x05, 0, 0, 0, 0};
    const uint8_t check_invalid[] = {0xf3, 0x0f, 0x1a, 0xe0};
    const uint8_t check_lower[] = {0xf3, 0x0f, 0x1a, 0xc1};
    const uint8_t check_upper[] = {0xf2, 0x0f, 0x1a, 0xc1};
    const uint8_t short_jump[] = {0xeb, 0};
    const uint8_t near_jump[] = {0xe9, 0, 0, 0, 0};
    const uint8_t bounded_jump[] = {0xf2, 0xe9, 0, 0, 0, 0};
    const uint8_t near_call[] = {0xe8, 0, 0, 0, 0};
    const uint8_t near_return[] = {0xc3};
    const uint8_t compact_save[] = {0x0f, 0xc7, 0x27};
    uint64_t* config = (a->seg[S_CS].selector & 3) == 3 ? &a->bndcfgu : &a->bndcfgs;
    uint64_t flags = a->flags, xcr0 = a->xcr0, stack = a->gpr[R_SP];
#ifdef X86_HAVE_APX
    bool apx = x86_has(a, X86_FEAT_APX);
    x86_set_feature(a, X86_FEAT_APX, false);
    a->xcr0 &= ~X86_XSTATE_APX;
#endif
    a->gpr[R_AX] = UINT64_C(0x100000100);
    step(core, "BNDMK is a NOP with MPX disabled", make, sizeof(make), AEMU_CORE_BUDGET);
    check(!a->bounds[0][0], "disabled BNDMK preserves bounds");

    x86_set_feature(a, X86_FEAT_MPX, true);
    check(x86_valid_xcr0(a, a->xcr0 | X86_XSTATE_MPX) &&
              !x86_valid_xcr0(a, a->xcr0 | X86_XSTATE_BNDREGS),
          "XCR0 MPX component dependency");
    a->xcr0 |= X86_XSTATE_MPX;
    *config = DATA | 1;
    step(core, "BNDMK ignores 67h in 64-bit mode", make_addr_prefix, sizeof(make_addr_prefix), AEMU_CORE_BUDGET);
    check(a->bounds[0][0] == UINT64_C(0x100000100) &&
              a->bounds[0][1] == ~UINT64_C(0x10000017f),
          "BNDMK uses a 64-bit base");
    step(core, "BNDMK rejects RIP-relative addressing", make_rip, sizeof(make_rip), AEMU_CORE_EXCEPTION);
    step(core, "BNDCL rejects BND4", check_invalid, sizeof(check_invalid), AEMU_CORE_EXCEPTION);
    a->gpr[R_CX] = a->bounds[0][0] - 1;
    step(core, "BNDCL faults below lower bound", check_lower, sizeof(check_lower), AEMU_CORE_EXCEPTION);
    check(a->bndstatus == 1, "BNDCL records a bounds violation");
    a->gpr[R_CX] = ~a->bounds[0][1] + 1;
    step(core, "BNDCU faults above upper bound", check_upper, sizeof(check_upper), AEMU_CORE_EXCEPTION);

    step(core, "short JMP preserves bounds", short_jump, sizeof(short_jump), AEMU_CORE_BUDGET);
    step(core, "BND JMP preserves bounds", bounded_jump, sizeof(bounded_jump), AEMU_CORE_BUDGET);
    check(a->bounds[0][0] == UINT64_C(0x100000100), "short and bounded jumps retain BND0");
    step(core, "legacy JMP clears bounds", near_jump, sizeof(near_jump), AEMU_CORE_BUDGET);
    check(!(a->bounds[0][0] | a->bounds[0][1]), "near JMP initializes bounds");

    a->gpr[R_SP] = RAM_SIZE - 16;
    step(core, "restore live bounds for CALL", make, sizeof(make), AEMU_CORE_BUDGET);
    step(core, "legacy CALL clears bounds", near_call, sizeof(near_call), AEMU_CORE_BUDGET);
    check(!a->bounds[0][0], "near CALL initializes bounds");
    a->gpr[R_SP] = RAM_SIZE - 16;
    uint64_t target = CODE + sizeof(near_return);
    check(aemu_core_write_ram(core, a->gpr[R_SP], &target, sizeof(target)), "write near return address");
    step(core, "restore live bounds for RET", make, sizeof(make), AEMU_CORE_BUDGET);
    step(core, "legacy RET clears bounds", near_return, sizeof(near_return), AEMU_CORE_BUDGET);
    check(!a->bounds[0][0], "near RET initializes bounds");

    step(core, "restore live bounds for XSAVEC", make, sizeof(make), AEMU_CORE_BUDGET);
    a->gpr[R_AX] = X86_XSTATE_MPX;
    a->gpr[R_DX] = 0;
    a->gpr[R_DI] = DATA;
    step(core, "XSAVEC saves MPX", compact_save, sizeof(compact_save), AEMU_CORE_BUDGET);
    uint64_t lower, status;
    check(aemu_core_read_ram(core, DATA + 576, &lower, sizeof(lower)) && lower == UINT64_C(0x100000100),
          "compacted BNDREGS offset");
    check(aemu_core_read_ram(core, DATA + 648, &status, sizeof(status)) && status == 1,
          "compacted BNDCSR offset");
    check(a->flags == flags, "MPX preserves flags");

    const uint8_t header[64] = {0};
    check(aemu_core_write_ram(core, DATA + 512, header, sizeof(header)), "clear MPX test header");
    memset(a->bounds, 0, sizeof(a->bounds));
    a->bndcfgs = a->bndcfgu = a->bndstatus = 0;
    x86_set_feature(a, X86_FEAT_MPX, false);
    a->xcr0 = xcr0;
    a->gpr[R_SP] = stack;
#ifdef X86_HAVE_APX
    x86_set_feature(a, X86_FEAT_APX, apx);
#endif
}

static void uintr_edges(AemuCore* core, CPUArchState* a) {
    const uint8_t clear[] = {0xf3, 0x0f, 0x01, 0xee};
    const uint8_t set[] = {0xf3, 0x0f, 0x01, 0xef};
    const uint8_t test[] = {0xf3, 0x0f, 0x01, 0xed};
    const uint8_t send[] = {0xf3, 0x41, 0x0f, 0xc7, 0xf0};
    const uint8_t uiret[] = {0xf3, 0x0f, 0x01, 0xec};
    uint64_t flags = a->flags, stack = a->gpr[R_SP];
    const uint64_t status_flags = OF | SF | ZF | AF | PF | CF;
    const uint64_t entry[2] = {1 | (63 << 8), DATA + 64};
    const uint64_t descriptor[2] = {2 | (0xf1 << 16), 0};

    step(core, "STUI requires UINTR", set, sizeof(set), AEMU_CORE_EXCEPTION);
    x86_set_feature(a, X86_FEAT_UINTR, true);
    step(core, "STUI requires CR4.UINTR", set, sizeof(set), AEMU_CORE_EXCEPTION);
    a->cr[4] |= X86_CR4_UINTR;
    step(core, "STUI", set, sizeof(set), AEMU_CORE_BUDGET);
    check(a->uintr.uif && a->flags == flags, "STUI changes only UIF");
    a->flags |= status_flags;
    step(core, "TESTUI", test, sizeof(test), AEMU_CORE_BUDGET);
    check((a->flags & status_flags) == CF, "TESTUI copies UIF and clears arithmetic flags");
    step(core, "CLUI", clear, sizeof(clear), AEMU_CORE_BUDGET);
    check(!a->uintr.uif, "CLUI clears UIF");
    step(core, "SENDUIPI requires a configured target table", send, sizeof(send), AEMU_CORE_EXCEPTION);

    check(aemu_core_write_ram(core, DATA, entry, sizeof(entry)), "write target entry");
    check(aemu_core_write_ram(core, DATA + 64, descriptor, sizeof(descriptor)), "write posted descriptor");
    a->uintr.target_table = DATA | 1;
    a->gpr[8] = 0;
    step(core, "SENDUIPI with notification suppression", send, sizeof(send), AEMU_CORE_BUDGET);
    uint64_t result[2];
    check(aemu_core_read_ram(core, DATA + 64, result, sizeof(result)) && result[0] == descriptor[0] &&
              result[1] == (UINT64_C(1) << 63),
          "SENDUIPI posts without a suppressed notification");
    a->gpr[8] = 1;
    step(core, "SENDUIPI checks target index", send, sizeof(send), AEMU_CORE_EXCEPTION);

    a->gpr[R_SP] = DATA + 128;
    uint64_t frame[3] = {UINT64_C(1) << 47, 2, DATA + 256};
    check(aemu_core_write_ram(core, DATA + 128, frame, sizeof(frame)), "write UIRET frame");
    step(core, "UIRET rejects noncanonical RIP", uiret, sizeof(uiret), AEMU_CORE_EXCEPTION);
    check(a->gpr[R_SP] == DATA + 128 && !a->uintr.uif, "faulting UIRET preserves interrupted state");
    frame[0] = CODE + sizeof(uiret);
    frame[1] = CF;
    check(aemu_core_write_ram(core, DATA + 128, frame, sizeof(frame)), "write valid UIRET frame");
    step(core, "UIRET", uiret, sizeof(uiret), AEMU_CORE_BUDGET);
    check(a->gpr[R_SP] == frame[2] && !a->uintr.uif && (a->flags & (CF | 2)) == (CF | 2),
          "UIRET restores RSP, arithmetic flags and UIF");

    a->cr[4] &= ~X86_CR4_UINTR;
    x86_set_feature(a, X86_FEAT_UINTR, false);
    a->uintr = (X86UserInterrupts){0};
    a->flags = flags;
    a->gpr[R_SP] = stack;
}

static void xsave_round_trip(AemuCore* core, CPUArchState* a) {
    static const uint8_t save[] = {0x0f, 0xae, 0x27};
    static const uint8_t compact_save[] = {0x0f, 0xc7, 0x27};
    static const uint8_t restore[] = {0x0f, 0xae, 0x2f};
    static const uint8_t cpuid[] = {0x0f, 0xa2};
    static const unsigned offsets[] = {0x440, 0x480, 0x680};
    static const unsigned sizes[] = {64, 512, 1024};
    for (unsigned i = 0; i < ARRAY_SIZE(offsets); i++) {
        a->gpr[R_AX] = 0x0d;
        a->gpr[R_CX] = 5 + i;
        step(core, "CPUID xstate component", cpuid, sizeof(cpuid), AEMU_CORE_BUDGET);
        check(a->gpr[R_AX] == sizes[i] && a->gpr[R_BX] == offsets[i], "CPUID xstate layout");
    }
    check(x86_valid_xcr0(a, a->xcr0) && !x86_valid_xcr0(a, a->xcr0 & ~X86_XSTATE_OPMASK) &&
              !x86_valid_xcr0(a, a->xcr0 & ~X86_XSTATE_YMM),
          "XCR0 AVX-512 dependency");
    a->gpr[R_DI] = DATA;
    a->gpr[R_AX] = X86_XSTATE_AVX | X86_XSTATE_ZMM;
    a->gpr[R_DX] = 0;
    a->opmask[7] = UINT64_C(0x123456789abcdef0);
    a->vec[7].q[5] = UINT64_C(0x5544332211223344);
    a->vec[23].q[7] = UINT64_C(0x9876543210fedcba);
    uint64_t mask = a->opmask[7], high = a->vec[7].q[5], reg = a->vec[23].q[7];
    step(core, "XSAVE", save, sizeof(save), AEMU_CORE_BUDGET);
    uint64_t word;
    check(aemu_core_read_ram(core, DATA + 0x440 + 7 * 8, &word, 8) && word == mask, "XSAVE k7 offset");
    check(aemu_core_read_ram(core, DATA + 0x480 + 7 * 32 + 8, &word, 8) && word == high,
          "XSAVE zmm7 offset");
    check(aemu_core_read_ram(core, DATA + 0x680 + 7 * 64 + 56, &word, 8) && word == reg,
          "XSAVE zmm23 offset");
    a->opmask[7] = a->vec[7].q[5] = a->vec[23].q[7] = 0;
    step(core, "XRSTOR", restore, sizeof(restore), AEMU_CORE_BUDGET);
    check(a->opmask[7] == mask && a->vec[7].q[5] == high && a->vec[23].q[7] == reg, "XRSTOR state");

    a->gpr[R_AX] = X86_XSTATE_ZMM;
    step(core, "XSAVEC", compact_save, sizeof(compact_save), AEMU_CORE_BUDGET);
    uint64_t xcomp = (UINT64_C(1) << 63) | X86_XSTATE_ZMM;
    check(aemu_core_read_ram(core, DATA + X86_XSAVE_HEADER + 8, &word, 8) && word == xcomp,
          "XSAVEC format");
    check(aemu_core_read_ram(core, DATA + X86_XSAVE_YMM_OFFSET + 7 * 8, &word, 8) && word == mask,
          "XSAVEC k7 offset with YMM omitted");
    a->opmask[7] = a->vec[7].q[5] = a->vec[23].q[7] = 0;
    a->gpr[R_AX] &= ~X86_XSTATE_OPMASK;
    step(core, "XRSTOR compact", restore, sizeof(restore), AEMU_CORE_BUDGET);
    check(a->opmask[7] == 0 && a->vec[7].q[5] == high && a->vec[23].q[7] == reg,
          "XRSTOR compact subset");
}

static void direct_stores(AemuCore* core, CPUArchState* a) {
    static const uint8_t movdiri32[] = {0x0f, 0x38, 0xf9, 0x0f};
    static const uint8_t movdiri64[] = {0x48, 0x0f, 0x38, 0xf9, 0x0f};
    static const uint8_t movdir64b[] = {0x66, 0x0f, 0x38, 0xf8, 0x07};
    static const uint8_t cldemote[] = {0x0f, 0x1c, 0x07};
    static const uint8_t serialize[] = {0x0f, 0x01, 0xe8};
    a->gpr[R_DI] = DATA;
    a->gpr[R_AX] = DATA + 64;
    a->gpr[R_CX] = UINT64_C(0x12345678deadbeef);
    uint64_t word = UINT64_MAX;
    check(aemu_core_write_ram(core, DATA, &word, sizeof(word)), "seed MOVDIRI");
    step(core, "MOVDIRI m32", movdiri32, sizeof(movdiri32), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, DATA, &word, sizeof(word)) &&
              word == UINT64_C(0xffffffffdeadbeef),
          "MOVDIRI write width");
    step(core, "MOVDIRI m64", movdiri64, sizeof(movdiri64), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, DATA, &word, sizeof(word)) && word == a->gpr[R_CX],
          "MOVDIRI m64 value");
    X86Vector source, destination;
    for (unsigned i = 0; i < ARRAY_SIZE(source.q); i++) {
        source.q[i] = word + i;
    }
    check(aemu_core_write_ram(core, DATA, &source, sizeof(source)), "seed MOVDIR64B");
    step(core, "MOVDIR64B", movdir64b, sizeof(movdir64b), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, DATA + 64, &destination, sizeof(destination)) &&
              !memcmp(&source, &destination, sizeof(source)),
          "MOVDIR64B data");
    a->gpr[R_DI] = UINT64_C(0x0000800000000000);
    step(core, "CLDEMOTE", cldemote, sizeof(cldemote), AEMU_CORE_BUDGET);
    step(core, "SERIALIZE", serialize, sizeof(serialize), AEMU_CORE_BUDGET);
#ifdef X86_HAVE_APX
    static const uint8_t apx_aadd[] = {0x62, 0xe4, 0xfc, 0x08, 0xfc, 0x1f};
    x86_set_feature(a, X86_FEAT_APX, true);
    a->xcr0 |= X86_XSTATE_APX;
    a->gpr[R_DI] = DATA;
    a->gpr[19] = 3;
    uint64_t flags = a->flags;
    step(core, "APX AADD", apx_aadd, sizeof(apx_aadd), AEMU_CORE_BUDGET);
    check(aemu_core_read_ram(core, DATA, &word, sizeof(word)) &&
              word == source.q[0] + 3 && a->flags == flags,
          "APX AADD memory and flags");
#endif
}

typedef enum CaseKind {
    VECTOR_CASE,
    MASK_CASE,
    STORE_CASE,
    GATHER_CASE,
    SCATTER_CASE,
    MASK_PAIR_CASE,
    LOW_VECTOR_CASE,
    APX_MASK_CASE,
} CaseKind;

static const char* const case_names[] = {
    [VECTOR_CASE] = "vectors",
    [MASK_CASE] = "opmask",
    [STORE_CASE] = "stores",
    [GATHER_CASE] = "gather",
    [SCATTER_CASE] = "scatter",
    [MASK_PAIR_CASE] = "mask-pair",
    [LOW_VECTOR_CASE] = "low-vector",
    [APX_MASK_CASE] = "apx-opmask",
};

static void instruction_records(AemuCore* core, CPUArchState* a, const char* path, CaseKind kind,
                                const char* seed_path) {
    FILE* stream = fopen(path, "rb");
    check(stream != NULL, path);
    int size;
    unsigned record = 0;
    bool indexed = kind == GATHER_CASE || kind == SCATTER_CASE;
    bool masks = kind == MASK_CASE || kind == APX_MASK_CASE;
    X86Vector seed[2];
    uint32_t mxcsr = 0x1f80;
    if (seed_path) {
        FILE* data = fopen(seed_path, "rb");
        uint8_t control[4];
        check(data && fread(seed, sizeof(seed), 1, data) == 1 &&
                  fread(control, sizeof(control), 1, data) == 1 && fgetc(data) == EOF &&
                  !ferror(data),
              seed_path);
        fclose(data);
        mxcsr = ldl_le_p(control);
    }
#ifdef X86_HAVE_APX
    if (kind == APX_MASK_CASE) {
        x86_set_feature(a, X86_FEAT_APX, true);
        a->xcr0 |= X86_XSTATE_APX;
    }
#endif
    while ((size = fgetc(stream)) != EOF) {
        char name[32];
        snprintf(name, sizeof(name), "instruction record %u", ++record);
        uint8_t bytes[15];
        check(size > 0 && size <= sizeof(bytes) && fread(bytes, 1, size, stream) == size, name);
        seed_registers(a);
        if (seed_path) {
            a->vec[18] = seed[0];
            a->vec[27] = seed[1];
        }
        memset(&a->vec[31], 0xcc, sizeof(X86Vector));
        if (kind == LOW_VECTOR_CASE) {
            a->vec[1] = a->vec[31];
            a->vec[2] = a->vec[18];
            a->vec[3] = a->vec[27];
        }
        a->opmask[2] = UINT64_C(0xf888321987654321);
        a->opmask[3] = UINT64_C(0xffffeeeeeeeeffff);
        a->gpr[9] = UINT64_C(0xaabb001122334455);
        a->gpr[R_DI] = DATA;
        a->flags = 0x8d7;
        a->mxcsr = mxcsr;
        if (indexed) {
            for (unsigned i = 0; i < 16; i++) {
                a->vec[14].l[i] = i - 1;
            }
            for (unsigned i = 0; i < 8; i++) {
                a->vec[13].q[i] = (uint64_t)i - 1;
            }
        }
        if (masks && !seed_path) {
            const uint64_t memory = UINT64_C(0x7654321089abcdef);
            check(aemu_core_write_ram(core, DATA, &memory, sizeof(memory)), name);
        } else {
            check(aemu_core_write_ram(core, DATA, &a->vec[18], sizeof(X86Vector)), name);
        }
        step(core, name, bytes, size, AEMU_CORE_BUDGET);
        if (masks) {
            X86Vector result = {.q = {a->opmask[3], a->flags & 0x8d5, a->gpr[9]}};
            check(aemu_core_read_ram(core, DATA, &result.q[3], 8), name);
            print_vector(&result, a->mxcsr, NULL);
        } else if (kind == MASK_PAIR_CASE) {
            X86Vector result = {.q = {a->opmask[2], a->opmask[3]}};
            print_vector(&result, a->mxcsr, NULL);
        } else if (kind == STORE_CASE || kind == SCATTER_CASE) {
            X86Vector result;
            check(aemu_core_read_ram(core, DATA, &result, sizeof(result)), name);
            print_vector(&result, a->mxcsr, indexed ? &a->opmask[1] : NULL);
        } else {
            print_vector(&a->vec[kind == LOW_VECTOR_CASE ? 1 : 31],
                         a->mxcsr, indexed ? &a->opmask[1] : NULL);
        }
    }
    check(!ferror(stream) && record, path);
    fclose(stream);
}

int main(int argc, char** argv) {
    unsigned kind = 0;
    if (argc == 3 || argc == 4) {
        while (kind < ARRAY_SIZE(case_names) && strcmp(argv[1], case_names[kind])) {
            kind++;
        }
    }
    check(argc == 1 || ((argc == 3 || argc == 4) && kind < ARRAY_SIZE(case_names)),
          "usage: avx512-core [CASE-KIND FILE [VECTOR-SEED]]");
    const char* model = "max,-apx,-amx-tile,-pku,-fsgsbase,-rdpid,-rdtscp";
    AemuCore* core = aemu_core_create_with_cpu(RAM_SIZE, model, NULL, 0);
    check(core != NULL, "core creation");
    MachineState* machine = (void*)core;
    CPUArchState* a = cpu_env(machine->cpu);
    a->cr[4] &= ~X86_CR4_LA57;               /* Exercise the 48-bit canonical address boundary. */
    a->cr[4] |= X86_CR4_OSXSAVE | (1U << 9); /* OSFXSR for legacy SSE encodings. */
    a->xcr0 = x86_supported_xcr0(a);
    if (argc >= 3) {
        instruction_records(core, a, argv[2], kind, argc == 4 ? argv[3] : NULL);
    } else {
        registers(core, a);
        opmask(core, a);
        memory(core, a);
        indexed_memory(core, a);
        half_conversion_sae(core, a);
        avx10_2_edge_cases(core, a);
        fp8_edge_cases(core, a);
        comx_edge_cases(core, a);
        movrs_edge_cases(core, a);
        saturating_convert_edge_cases(core, a);
        minmax_edge_cases(core, a);
        bmm_edge_cases(core, a);
        aux2_edge_cases(core, a);
        user_register_edges(core, a);
        user_msr_edges(core, a);
        mpx_edges(core, a);
        uintr_edges(core, a);
        partial_move_edge_cases(core, a);
        bf16_edge_cases(core, a);
        xsave_round_trip(core, a);
        direct_stores(core, a);
    }
    aemu_core_destroy(core);
    if (argc == 1) {
        puts("AVX-512 register, opmask, memory and XSAVE checks passed");
    }
    return 0;
}
