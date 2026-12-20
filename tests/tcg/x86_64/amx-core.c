/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "aemu/core.h"
#include "exec/interp-runtime.h"

enum { CODE = 0x1000,
       DATA = 0x2000,
       SAVE = 0x3000,
       STACK = 0x7000,
       RETURN = 0x7100,
       OUTPUT = 0x9000,
       OUTPUT_SIZE = 1800 + 17 * 64 + 10 * 1024 + 4,
       RAM_SIZE = 0x10000 };

static const uint8_t ldtilecfg[] = {0xc4, 0xe2, 0x78, 0x49, 0x07};
static const uint8_t tileloadd[] = {0xc4, 0xe2, 0x7b, 0x4b, 0x04, 0x0f};
static const uint8_t tilestored[] = {0xc4, 0xe2, 0x7a, 0x4b, 0x04, 0x0f};
static const uint8_t release[] = {0xc4, 0xe2, 0x78, 0x49, 0xc0};
static const uint8_t xsave[] = {0x0f, 0xae, 0x27};
static const uint8_t xsavec[] = {0x0f, 0xc7, 0x27};
static const uint8_t xrstor[] = {0x0f, 0xae, 0x2f};

static void check(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "AMX: %s failed\n", what);
        exit(1);
    }
}

static void step(AemuCore* core, const uint8_t* insn, unsigned size,
                 AemuCoreStop stop, const char* name) {
    check(aemu_core_write_ram(core, CODE, insn, size), "write code");
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "set PC");
    AemuCoreResult result = aemu_core_run(core, 1);
    check(result.stop == stop &&
              result.pc == (stop == AEMU_CORE_BUDGET ? CODE + size : CODE),
          name);
}

static void run_guest(AemuCore* core, CPUArchState* a, const char* path) {
    FILE* stream = fopen(path, "rb");
    check(stream != NULL, "open AMX fixture");
    uint8_t code[4096];
    size_t size = fread(code, 1, sizeof(code), stream);
    check(size && feof(stream) && !ferror(stream), "read AMX fixture");
    fclose(stream);
    const uint64_t return_pc = RETURN;
    const uint8_t trap[] = {0x0f, 0x0b};
    check(aemu_core_write_ram(core, CODE, code, size), "write AMX fixture");
    check(aemu_core_write_ram(core, STACK, &return_pc, sizeof(return_pc)), "write return address");
    check(aemu_core_write_ram(core, RETURN, trap, sizeof(trap)), "write return trap");
    a->gpr[R_DI] = OUTPUT;
    a->gpr[R_SP] = STACK;
    check(aemu_core_write_reg(core, AEMU_CORE_PC, CODE), "set AMX entry");
    AemuCoreResult result = aemu_core_run(core, 2048);
    if (result.stop != AEMU_CORE_EXCEPTION || result.pc != RETURN) {
        fprintf(stderr, "AMX fixture stopped at %#" PRIx64 " with reason %u\n",
                result.pc, result.stop);
    }
    check(result.stop == AEMU_CORE_EXCEPTION && result.pc == RETURN, "run AMX fixture");
    uint8_t output[OUTPUT_SIZE];
    check(aemu_core_read_ram(core, OUTPUT, output, sizeof(output)), "read AMX fixture result");
    for (unsigned i = 0; i < sizeof(output); i++) {
        printf("%02x", output[i]);
    }
    putchar('\n');
}

static void edge_cases(AemuCore* core, CPUArchState* a) {
    uint8_t config[64] = {[0] = 1, [16] = 8, [48] = 2};
    const uint64_t rows[] = {UINT64_C(0x123456789abcdeff), UINT64_C(0x77f95a0efc801034)};
    a->gpr[R_DI] = DATA;
    check(aemu_core_write_ram(core, DATA, config, sizeof(config)), "write TILECFG");
    step(core, ldtilecfg, sizeof(ldtilecfg), AEMU_CORE_BUDGET, "valid TILECFG");

    check(aemu_core_write_ram(core, DATA, rows, sizeof(rows)), "write tile rows");
    memset(a->tile[0], 0xcc, sizeof(a->tile[0]));
    a->gpr[R_CX] = UINT64_C(1) << 47;
    step(core, tileloadd, sizeof(tileloadd), AEMU_CORE_EXCEPTION, "second row noncanonical");
    check(a->tilecfg[1] == 1 && ldq_le_p(a->tile[0][0]) == rows[0] &&
              ldq_le_p(a->tile[0][0] + 8) == 0 && ldq_le_p(a->tile[0][1]) == 0,
          "fault makes exactly one row visible and clears its padding");
    a->gpr[R_CX] = 8;
    uint64_t changed = 0;
    check(aemu_core_write_ram(core, DATA, &changed, sizeof(changed)), "replace completed row input");
    step(core, tileloadd, sizeof(tileloadd), AEMU_CORE_BUDGET, "restart tile load");
    check(a->tilecfg[1] == 0 && ldq_le_p(a->tile[0][0]) == rows[0] &&
              ldq_le_p(a->tile[0][1]) == rows[1],
          "restart skips the completed row");

    a->gpr[R_DI] = DATA + 64;
    a->gpr[R_CX] = UINT64_C(1) << 47;
    step(core, tilestored, sizeof(tilestored), AEMU_CORE_EXCEPTION, "second store row noncanonical");
    uint64_t stored[2];
    check(a->tilecfg[1] == 1 && aemu_core_read_ram(core, DATA + 64, stored, sizeof(stored)) &&
              stored[0] == rows[0] && stored[1] == 0,
          "store fault leaves only the completed row");
    check(aemu_core_write_ram(core, DATA + 64, &changed, sizeof(changed)), "replace completed store row");
    a->gpr[R_CX] = 8;
    step(core, tilestored, sizeof(tilestored), AEMU_CORE_BUDGET, "restart tile store");
    check(a->tilecfg[1] == 0 && aemu_core_read_ram(core, DATA + 64, stored, sizeof(stored)) &&
              stored[0] == 0 && stored[1] == rows[1],
          "restart skips the completed store row");

    a->gpr[R_DI] = DATA;
    config[2] = 1;
    check(aemu_core_write_ram(core, DATA, config, sizeof(config)), "write malformed TILECFG");
    step(core, ldtilecfg, sizeof(ldtilecfg), AEMU_CORE_EXCEPTION, "reject reserved TILECFG byte");
    check(a->tilecfg[0] == 1 && ldq_le_p(a->tile[0][1]) == rows[1],
          "failed LDTILECFG preserves configuration and data");
    config[2] = 0;

    a->gpr[R_DI] = SAVE;
    a->gpr[R_AX] = X86_XSTATE_AMX;
    a->gpr[R_DX] = 0;
    step(core, xsave, sizeof(xsave), AEMU_CORE_BUDGET, "save tile state");
    uint8_t image[X86_XSAVE_AREA_SIZE];
    check(aemu_core_read_ram(core, SAVE, image, sizeof(image)), "read standard XSAVE");
    check(ldq_le_p(image + X86_XSAVE_HEADER) == X86_XSTATE_AMX &&
              !memcmp(image + X86_XSAVE_TILECFG_OFFSET, config, sizeof(config)) &&
              ldq_le_p(image + X86_XSAVE_TILEDATA_OFFSET + 64) == rows[1],
          "AMX standard XSAVE offsets");
    image[X86_XSAVE_TILECFG_OFFSET + 2] = 1;
    check(aemu_core_write_ram(core, SAVE, image, sizeof(image)), "write corrupt saved TILECFG");
    step(core, release, sizeof(release), AEMU_CORE_BUDGET, "initialize AMX state");
    a->gpr[R_DI] = SAVE + 0x3000;
    step(core, xsavec, sizeof(xsavec), AEMU_CORE_BUDGET, "save compact AMX init state");
    uint64_t inuse;
    check(aemu_core_read_ram(core, SAVE + 0x3000 + X86_XSAVE_HEADER, &inuse, sizeof(inuse)) && !inuse,
          "released AMX state is absent from XSTATE_BV");
    a->gpr[R_DI] = SAVE;
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_BUDGET, "restore unsupported TILECFG");
    check(a->tilecfg[0] == 0 && ldq_le_p(a->tile[0][1]) == rows[1],
          "XRSTOR initializes unsupported TILECFG and still restores TILEDATA");
    image[X86_XSAVE_TILECFG_OFFSET + 2] = 0;
    check(aemu_core_write_ram(core, SAVE, image, sizeof(image)), "write corrected saved TILECFG");
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_BUDGET, "restore tile state");
    step(core, xsavec, sizeof(xsavec), AEMU_CORE_BUDGET, "save compact tile state");
    check(aemu_core_read_ram(core, SAVE, image, sizeof(image)), "read compact XSAVE");
    check(ldq_le_p(image + X86_XSAVE_HEADER + 8) == (UINT64_C(1) << 63 | X86_XSTATE_AMX) &&
              !memcmp(image + X86_XSAVE_YMM_OFFSET, config, sizeof(config)) &&
              ldq_le_p(image + X86_XSAVE_YMM_OFFSET + 128) == rows[1],
          "AMX compact XSAVE offsets");
    step(core, release, sizeof(release), AEMU_CORE_BUDGET, "clear state before compact restore");
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_BUDGET, "restore compact tile state");
    check(a->tilecfg[0] == 1 && ldq_le_p(a->tile[0][1]) == rows[1], "compact tile restore");

    a->xfd = X86_XSTATE_TILEDATA;
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_EXCEPTION, "XFD blocks non-init XRSTOR");
    check(a->tilecfg[0] == 1 && ldq_le_p(a->tile[0][1]) == rows[1],
          "XFD fault preserves the previous state");
    a->gpr[R_DI] = SAVE + 0x3000;
    step(core, xsave, sizeof(xsave), AEMU_CORE_BUDGET, "XFD permits standard XSAVE");
    check(aemu_core_read_ram(core, SAVE + 0x3000, image, sizeof(image)), "read XFD XSAVE");
    check(ldq_le_p(image + X86_XSAVE_HEADER) == X86_XSTATE_TILECFG &&
              ldq_le_p(image + X86_XSAVE_TILEDATA_OFFSET + 64) == 0,
          "XSAVE writes init TILEDATA while XFD is active");
    check(aemu_core_write_ram(core, SAVE + 0x3000 + X86_XSAVE_YMM_OFFSET + 128,
                              &rows[1], sizeof(rows[1])),
          "set compact TILEDATA sentinel");
    step(core, xsavec, sizeof(xsavec), AEMU_CORE_BUDGET, "XFD permits compact XSAVE");
    check(aemu_core_read_ram(core, SAVE + 0x3000, image, sizeof(image)), "read XFD XSAVEC");
    check(ldq_le_p(image + X86_XSAVE_HEADER) == X86_XSTATE_TILECFG &&
              ldq_le_p(image + X86_XSAVE_HEADER + 8) == (UINT64_C(1) << 63 | X86_XSTATE_AMX) &&
              ldq_le_p(image + X86_XSAVE_YMM_OFFSET + 128) == rows[1],
          "XSAVEC retains the layout but skips XFD-disabled TILEDATA");
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_BUDGET, "XFD permits init XRSTOR");
    check(a->tilecfg[0] == 1 && !a->tile_in_use && !ldq_le_p(a->tile[0][1]),
          "init XRSTOR clears TILEDATA");
    a->xfd = 0;

    a->xcr0 &= ~X86_XSTATE_AMX;
    step(core, release, sizeof(release), AEMU_CORE_EXCEPTION, "AMX requires both XCR0 bits");
    check(a->tilecfg[0] == 1, "disabled TILERELEASE preserves tile state");
}

static void compute_gating(AemuCore* core, CPUArchState* a) {
    const struct {
        X86Feature feature;
        uint8_t code[5];
    } cases[] = {
        {X86_FEAT_AMX_BF16, {0xc4, 0xe2, 0x6a, 0x5c, 0xc1}},
        {X86_FEAT_AMX_FP16, {0xc4, 0xe2, 0x6b, 0x5c, 0xc1}},
        {X86_FEAT_AMX_COMPLEX, {0xc4, 0xe2, 0x68, 0x6c, 0xc1}},
        {X86_FEAT_AMX_FP8, {0xc4, 0xe5, 0x68, 0xfd, 0xc1}},
    };
    a->xcr0 |= X86_XSTATE_AMX;
    const uint32_t sentinel = UINT32_C(0x3f800000);
    for (unsigned t = 0; t < 3; t++) {
        a->tilecfg[16 + 2 * t] = 4;
        a->tilecfg[48 + t] = 1;
    }
    for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
        a->tilecfg[1] = 1;
        stl_le_p(a->tile[0][0], sentinel);
        x86_set_feature(a, cases[i].feature, false);
        step(core, cases[i].code, sizeof(cases[i].code), AEMU_CORE_EXCEPTION, "disabled AMX feature");
        x86_set_feature(a, cases[i].feature, true);
        a->xfd = X86_XSTATE_TILEDATA;
        step(core, cases[i].code, sizeof(cases[i].code), AEMU_CORE_EXCEPTION, "XFD blocks TMUL");
        check(a->tilecfg[1] == 1 && ldl_le_p(a->tile[0][0]) == sentinel,
              "rejected TMUL preserves destination and restart row");
        a->xfd = 0;
        step(core, cases[i].code, sizeof(cases[i].code), AEMU_CORE_BUDGET, "enabled AMX feature");
        check(a->tilecfg[1] == 0, "successful TMUL clears the restart row");
    }
}

static void row_edges(AemuCore* core, CPUArchState* a) {
    const uint8_t move[] = {0x62, 0xf2, 0x7d, 0x48, 0x4a, 0xc0};
    const uint8_t mask[] = {0x62, 0xf2, 0x7d, 0x49, 0x4a, 0xc0};
    const uint8_t high_tile[] = {0x62, 0xd2, 0x7d, 0x48, 0x4a, 0xc0};
    const uint8_t reserved_v[] = {0x62, 0xf3, 0x75, 0x48, 0x07, 0xc0, 0};
    const uint8_t reserved_pp[] = {0x62, 0xf3, 0x7c, 0x48, 0x77, 0xc0, 0};
    const uint8_t memory_form[] = {0x62, 0xf2, 0x7d, 0x48, 0x4a, 0x07};
    const X86Vector sentinel = {.b = {[0 ... 63] = 0xab}};

    a->gpr[R_AX] = 0x70;
    a->vec[0] = sentinel;
    a->tilecfg[1] = 1;
    memset(a->tile[0][0], 0x5a, 64); /* XRSTOR can leave nonzero bytes beyond COLSB. */
    x86_set_feature(a, X86_FEAT_AMX_AVX512, false);
    x86_set_feature(a, X86_FEAT_ACE, false);
    step(core, move, sizeof(move), AEMU_CORE_EXCEPTION, "AMX-AVX512 CPUID gating");
    x86_set_feature(a, X86_FEAT_AMX_AVX512, true);
    x86_set_feature(a, X86_FEAT_ACE, true);
    a->xcr0 &= ~X86_XSTATE_ZMM;
    step(core, move, sizeof(move), AEMU_CORE_EXCEPTION, "AMX row requires ZMM state");
    a->xcr0 |= X86_XSTATE_ZMM;
    a->xcr0 &= ~X86_XSTATE_AMX;
    step(core, move, sizeof(move), AEMU_CORE_EXCEPTION, "AMX row requires tile state");
    a->xcr0 |= X86_XSTATE_AMX;
    step(core, mask, sizeof(mask), AEMU_CORE_EXCEPTION, "AMX row rejects opmask");
    step(core, high_tile, sizeof(high_tile), AEMU_CORE_EXCEPTION, "AMX row rejects high tile encoding");
    step(core, reserved_v, sizeof(reserved_v), AEMU_CORE_EXCEPTION, "AMX immediate row reserves VVVV");
    step(core, reserved_pp, sizeof(reserved_pp), AEMU_CORE_EXCEPTION, "AMX row rejects reserved opcode prefix");
    step(core, memory_form, sizeof(memory_form), AEMU_CORE_EXCEPTION, "AMX row requires a tile register");
    a->tilecfg[48] = 0;
    step(core, move, sizeof(move), AEMU_CORE_EXCEPTION, "AMX row requires configured tile");
    a->tilecfg[48] = 1;
    a->tilecfg[16] = 5;
    step(core, move, sizeof(move), AEMU_CORE_EXCEPTION, "AMX row requires dword-aligned width");
    a->tilecfg[16] = 4;
    a->cr[0] |= 8;
    step(core, move, sizeof(move), AEMU_CORE_EXCEPTION, "TS blocks AMX row");
    a->cr[0] &= ~8U;
    a->xfd = X86_XSTATE_TILEDATA;
    step(core, move, sizeof(move), AEMU_CORE_EXCEPTION, "XFD blocks AMX row");
    a->xfd = 0;
    check(a->tilecfg[1] == 1 && !memcmp(&a->vec[0], &sentinel, sizeof(sentinel)),
          "rejected AMX row leaves destination and start row intact");
    step(core, move, sizeof(move), AEMU_CORE_BUDGET, "AMX row read");
    X86Vector expected = {.l = {UINT32_C(0x5a5a5a5a)}};
    check(!a->tilecfg[1] && !memcmp(&a->vec[0], &expected, sizeof(expected)),
          "AMX row zeroes padding and clears start row");
    a->gpr[R_AX] = 0x71;
    a->tilecfg[1] = 1;
    step(core, move, sizeof(move), AEMU_CORE_BUDGET, "AMX row outside the tile");
    expected = (X86Vector){0};
    check(!a->tilecfg[1] && !memcmp(&a->vec[0], &expected, sizeof(expected)),
          "AMX row outside the tile zeroes the destination and clears start row");
}

static void ace_edges(AemuCore* core, CPUArchState* a) {
    const uint8_t bsrinit[] = {0xc4, 0xe2, 0xfb, 0x49, 0xc0};
    const uint8_t bsrload[] = {0x62, 0xf6, 0xec, 0x40, 0x95, 0x07};
    const uint8_t bsrstore[] = {0x62, 0xf6, 0x7f, 0x48, 0x95, 0x07};
    const uint8_t bsrstore_ss[] = {0x62, 0xf6, 0x7f, 0x48, 0x95, 0x45, 0};
    const uint8_t bsrmask[] = {0x62, 0xf6, 0xec, 0x41, 0x95, 0x07};
    const uint8_t bsrinvalid[] = {0x62, 0xf6, 0xec, 0x40, 0x95, 0x0f};
    const uint8_t move[] = {0x62, 0x92, 0x95, 0x48, 0x4a, 0xfb};     /* tmm7, zmm27, r13d */
    const uint8_t move_apx[] = {0x62, 0xb2, 0xed, 0x40, 0x4b, 0xfa}; /* tmm7, zmm18, r18d */
    const uint8_t tilezero[] = {0xc4, 0xe2, 0x7b, 0x49, 0xf8};
    const uint8_t tdpbssd[] = {0xc4, 0xe2, 0x6b, 0x5e, 0xc1};
    const uint8_t top4bssd[] = {0x62, 0xb2, 0x27, 0x40, 0x5e, 0xfa};
    const uint8_t top4mask[] = {0x62, 0xb2, 0x27, 0x41, 0x5e, 0xfa};
    const uint8_t top4high[] = {0x62, 0xa2, 0x27, 0x40, 0x5e, 0xfa};
    const uint8_t cpuid[] = {0x0f, 0xa2};
    X86Vector initial[2], populated[2];
    memset(initial, X86_ACE_SCALE_INIT, sizeof(initial));
    memset(&populated[0], 0xa4, sizeof(populated[0]));
    memset(&populated[1], 0x52, sizeof(populated[1]));

    uint8_t config[64] = {2};
    a->gpr[R_DI] = DATA;
    check(aemu_core_write_ram(core, DATA, config, sizeof(config)), "write palette 2 TILECFG");
    a->xcr0 &= ~X86_XSTATE_SCALEDATA;
    step(core, ldtilecfg, sizeof(ldtilecfg), AEMU_CORE_EXCEPTION, "palette 2 requires SCALEDATA");
    a->xcr0 |= X86_XSTATE_SCALEDATA;
    x86_set_feature(a, X86_FEAT_ACE, false);
    step(core, ldtilecfg, sizeof(ldtilecfg), AEMU_CORE_EXCEPTION, "palette 2 requires ACE");
    x86_set_feature(a, X86_FEAT_ACE, true);
    check(a->tilecfg[0] == 1, "rejected palette 2 preserves old TILECFG");
    step(core, top4bssd, sizeof(top4bssd), AEMU_CORE_EXCEPTION, "outer products require palette 2");

    a->xfd = X86_XSTATE_TILEDATA;
    memcpy(a->scaledata, populated, sizeof(populated));
    step(core, ldtilecfg, sizeof(ldtilecfg), AEMU_CORE_BUDGET, "palette 2 LDTILECFG ignores XFD");
    check(a->tilecfg[0] == 2 && !memcmp(a->scaledata, initial, sizeof(initial)),
          "palette load initializes BSR");
    step(core, bsrinit, sizeof(bsrinit), AEMU_CORE_EXCEPTION, "BSRINIT checks shared XFD bit");
    step(core, top4bssd, sizeof(top4bssd), AEMU_CORE_EXCEPTION, "XFD blocks outer products");
    a->xfd = 0;
    a->xcr0 &= ~(X86_XSTATE_AVX | X86_XSTATE_ZMM);
    a->cr[0] |= 8;
    memcpy(a->scaledata, populated, sizeof(populated));
    step(core, bsrinit, sizeof(bsrinit), AEMU_CORE_BUDGET, "BSRINIT accesses no vector state");
    check(!memcmp(a->scaledata, initial, sizeof(initial)), "BSRINIT initializes both halves");
    step(core, bsrload, sizeof(bsrload), AEMU_CORE_EXCEPTION, "BSRMOVF needs vector state");
    a->xcr0 |= X86_XSTATE_AVX | X86_XSTATE_ZMM;
    step(core, top4bssd, sizeof(top4bssd), AEMU_CORE_EXCEPTION, "TS blocks outer products");
    a->cr[0] &= ~8U;
    step(core, top4mask, sizeof(top4mask), AEMU_CORE_EXCEPTION, "outer products reject opmasks");
    step(core, top4high, sizeof(top4high), AEMU_CORE_EXCEPTION, "outer products reject high tiles");
    check(!a->tile_in_use, "faulting outer products preserve tile state");
    step(core, bsrmask, sizeof(bsrmask), AEMU_CORE_EXCEPTION, "BSRMOVF rejects masks");
    step(core, bsrinvalid, sizeof(bsrinvalid), AEMU_CORE_EXCEPTION, "BSRMOVF requires bsr0");
    a->gpr[R_DI] = UINT64_C(1) << 47;
    step(core, bsrload, sizeof(bsrload), AEMU_CORE_EXCEPTION, "BSRMOVF rejects noncanonical addresses");
    check(!memcmp(a->scaledata, initial, sizeof(initial)), "faulting BSR writes preserve both halves");
    step(core, bsrstore, sizeof(bsrstore), AEMU_CORE_EXCEPTION, "BSRMOVH GP on noncanonical destination");
    a->gpr[R_BP] = a->gpr[R_DI];
    step(core, bsrstore_ss, sizeof(bsrstore_ss), AEMU_CORE_EXCEPTION,
         "BSRMOVH SS on noncanonical stack destination");
    AemuCoreException exception;
    check(aemu_core_get_exception(core, &exception), "read BSR stack fault");
#ifdef CONFIG_USER_ONLY
    check(exception.code == SIGBUS, "BSR stack fault raises SIGBUS");
#else
    check(exception.code == 12, "BSR stack fault is #SS");
#endif

    a->gpr[R_DI] = DATA;
    config[16] = 64;
    check(aemu_core_write_ram(core, DATA, config, sizeof(config)), "write palette 2 reserved byte");
    a->gpr[13] = 3;
    a->vec[27] = populated[1];
    step(core, move, sizeof(move), AEMU_CORE_BUDGET, "TILEMOVROW high ZMM to tile 7");
    check(!memcmp(a->tile[7][3], &populated[1], X86_AMX_ROW_BYTES) && !a->tile[3][3][0],
          "TILEMOVROW uses ModRM.reg for the destination");
    a->vec[18] = populated[0];
#ifdef X86_HAVE_APX
    a->gpr[18] = 13;
    step(core, move_apx, sizeof(move_apx), AEMU_CORE_BUDGET, "TILEMOVCOL selects r18d");
    for (unsigned row = 0; row < X86_AMX_ROWS; row++) {
        check(ldl_le_p(a->tile[7][row] + 13 * 4) == populated[0].l[row],
              "TILEMOVCOL uses all five selector bits and selects column 13");
    }
#else
    step(core, move_apx, sizeof(move_apx), AEMU_CORE_EXCEPTION, "TILEMOVCOL needs APX for r18d");
#endif
    step(core, ldtilecfg, sizeof(ldtilecfg), AEMU_CORE_EXCEPTION, "palette 2 reserved byte faults");
    check(a->tilecfg[0] == 2 && a->tile[7][3][0] == populated[1].b[0], "invalid config preserves tile");
    step(core, tdpbssd, sizeof(tdpbssd), AEMU_CORE_EXCEPTION, "palette 2 rejects TMUL");
    step(core, tileloadd, sizeof(tileloadd), AEMU_CORE_EXCEPTION, "palette 2 rejects TILELOADD");
    step(core, tilestored, sizeof(tilestored), AEMU_CORE_EXCEPTION, "palette 2 rejects TILESTORED");
    step(core, tilezero, sizeof(tilezero), AEMU_CORE_BUDGET, "palette 2 allows TILEZERO");
    check(!a->tile_in_use && !a->tile[7][3][0], "TILEZERO clears palette 2 tile state");

    a->gpr[R_AX] = 0x0d;
    a->gpr[R_CX] = 20;
    step(core, cpuid, sizeof(cpuid), AEMU_CORE_BUDGET, "CPUID SCALEDATA layout");
    check(a->gpr[R_AX] == sizeof(populated) && a->gpr[R_BX] == X86_XSAVE_SCALEDATA_OFFSET &&
              a->gpr[R_CX] == 2 && !a->gpr[R_DX],
          "SCALEDATA is aligned with shared XFD control");

    uint8_t image[X86_XSAVE_AREA_SIZE] = {0};
    check(aemu_core_write_ram(core, SAVE, image, sizeof(image)), "clear ACE XSAVE image");
    a->gpr[R_DI] = SAVE;
    a->gpr[R_AX] = X86_XSTATE_SCALEDATA;
    memcpy(a->scaledata, populated, sizeof(populated));
    step(core, xsave, sizeof(xsave), AEMU_CORE_BUDGET, "standard XSAVE with SCALEDATA only");
    check(aemu_core_read_ram(core, SAVE, image, sizeof(image)) &&
              ldq_le_p(image + X86_XSAVE_HEADER) == X86_XSTATE_SCALEDATA &&
              !memcmp(image + X86_XSAVE_SCALEDATA_OFFSET, populated, sizeof(populated)),
          "standard SCALEDATA offset and ordering");
    a->xfd = X86_XSTATE_TILEDATA;
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_EXCEPTION, "XFD blocks non-init SCALEDATA restore");
#ifdef CONFIG_USER_ONLY
    check(aemu_core_get_exception(core, &exception) && exception.code == SIGILL,
          "SCALEDATA XFD uses the Linux-user AMX fault path");
#else
    check(a->xfd_err == X86_XSTATE_TILEDATA, "SCALEDATA reports the shared XFD bit");
#endif
    check(!memcmp(a->scaledata, populated, sizeof(populated)), "XFD fault preserves SCALEDATA");
    step(core, xsave, sizeof(xsave), AEMU_CORE_BUDGET, "XFD permits standard SCALEDATA save");
    check(aemu_core_read_ram(core, SAVE, image, sizeof(image)) &&
              !ldq_le_p(image + X86_XSAVE_HEADER) &&
              !memcmp(image + X86_XSAVE_SCALEDATA_OFFSET, initial, sizeof(initial)),
          "standard XSAVE writes init contents when SCALEDATA is disabled");
    a->xfd = 0;
    step(core, xsavec, sizeof(xsavec), AEMU_CORE_BUDGET, "compacted ACE XSAVE");
    check(aemu_core_read_ram(core, SAVE, image, sizeof(image)) &&
              ldq_le_p(image + X86_XSAVE_HEADER) == X86_XSTATE_SCALEDATA &&
              ldq_le_p(image + X86_XSAVE_HEADER + 8) == (UINT64_C(1) << 63 | X86_XSTATE_SCALEDATA) &&
              !memcmp(image + X86_XSAVE_YMM_OFFSET, populated, sizeof(populated)),
          "compacted SCALEDATA offset and ordering");
    step(core, bsrinit, sizeof(bsrinit), AEMU_CORE_BUDGET, "reset BSR before compact restore");
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_BUDGET, "compacted ACE XRSTOR");
    check(!memcmp(a->scaledata, populated, sizeof(populated)), "compacted XRSTOR restores BSR");
    a->xfd = X86_XSTATE_TILEDATA;
    step(core, xsavec, sizeof(xsavec), AEMU_CORE_BUDGET, "XFD allows compact SCALEDATA save");
    check(aemu_core_read_ram(core, SAVE, image, sizeof(image)) &&
              !ldq_le_p(image + X86_XSAVE_HEADER) &&
              !memcmp(image + X86_XSAVE_YMM_OFFSET, populated, sizeof(populated)),
          "compacted XSAVE skips XFD-disabled SCALEDATA payload");
    step(core, xrstor, sizeof(xrstor), AEMU_CORE_BUDGET, "XFD allows init SCALEDATA restore");
    check(!memcmp(a->scaledata, initial, sizeof(initial)), "XRSTOR restores init scale with XFD");
    memcpy(a->scaledata, populated, sizeof(populated));
    step(core, release, sizeof(release), AEMU_CORE_BUDGET, "TILERELEASE ignores XFD");
    check(!a->tilecfg[0] && !memcmp(a->scaledata, initial, sizeof(initial)),
          "TILERELEASE initializes tile configuration and BSR");
}

int main(int argc, char** argv) {
    check(argc == 2, "usage: amx-core AMX-GUEST-BINARY");
    AemuCore* core = aemu_core_create_with_cpu(RAM_SIZE, "max", NULL, 0);
    check(core != NULL, "create core");
    MachineState* machine = (void*)core;
    CPUArchState* a = cpu_env(machine->cpu);
    a->cr[4] &= ~X86_CR4_LA57;               /* Exercise the 48-bit canonical address boundary. */
    a->cr[4] |= X86_CR4_OSXSAVE | (1U << 9); /* OSFXSR for the MXCSR check. */
    a->xfd = 0;                              /* The fixture uses tile data immediately. */
    a->xcr0 = X86_XSTATE_X87 | X86_XSTATE_ACE | X86_XSTATE_AVX | X86_XSTATE_ZMM;
#ifdef X86_HAVE_APX
    x86_set_feature(a, X86_FEAT_APX, true);
    a->xcr0 |= X86_XSTATE_APX;
#endif
    run_guest(core, a, argv[1]);
    edge_cases(core, a);
    compute_gating(core, a);
    row_edges(core, a);
    ace_edges(core, a);
    aemu_core_destroy(core);
    return 0;
}
