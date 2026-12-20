/* Identity, cache geometry and ISA profile are registered together.
 * CACHE describes CLIDR, L1D, L1I and L2 in selector order. */

#define ARM_NAMED(id, name, ...) ARM_MODEL(id, name, name, __VA_ARGS__)

ARM_NAMED(cortex_a53, "cortex-a53", NULL,
        "Armv8.0-A with CRC32 and crypto.",
        .init_isar = arm_v8, .midr = 0x410fd034, .ctr = 0x84448004,
        CACHE(0x0a200023, CCSIDR(4, 128, 7), CCSIDR(1, 512, 2), CCSIDR(16, 1024, 7)))

ARM_NAMED(cortex_a57, "cortex-a57", NULL,
        "Armv8.0-A with Cortex-A57 identity and cache geometry.",
        .init_isar = arm_v8, .midr = 0x411fd070, .ctr = 0x8444c004,
        CACHE(0x0a200023, CCSIDR(4, 128, 7), CCSIDR(3, 256, 2), CCSIDR(16, 2048, 7)))

ARM_NAMED(cortex_a72, "cortex-a72", NULL,
        "Armv8.0-A with Cortex-A72 identity and cache geometry.",
        .init_isar = arm_v8, .midr = 0x410fd083, .ctr = 0x8444c004,
        CACHE(0x0a200023, CCSIDR(4, 128, 7), CCSIDR(3, 256, 2), CCSIDR(16, 1024, 7)))

ARM_NAMED(cortex_a55, "cortex-a55", NULL,
        "Armv8.2-A with DotProd, LRCPC and SSBS.",
        .init_isar = arm_v82, .midr = 0x412fd050, .ctr = 0x84448004,
        CACHE(0x82000023, CCSIDR(4, 128, 7), CCSIDR(4, 128, 2), CCSIDR(16, 512, 7)))

ARM_NAMED(cortex_a76, "cortex-a76", NULL,
        "Armv8.2-A with DotProd, LRCPC and SSBS.",
        .init_isar = arm_v82, .midr = 0x414fd0b1, .ctr = 0x8444c004,
        CACHE(0x82000023, CCSIDR(4, 256, 7), CCSIDR(4, 256, 2), CCSIDR(8, 1024, 7)))

ARM_NAMED(neoverse_n1, "neoverse-n1", NULL,
        "Armv8.2-A with DotProd, LRCPC and SSBS2.",
        .init_isar = neoverse_n1, .midr = 0x414fd0c1, .ctr = 0x8444c004,
        CACHE(0x82000023, CCSIDR(4, 256, 7), CCSIDR(4, 256, 2), CCSIDR(8, 2048, 7)))

ARM_NAMED(neoverse_v1, "neoverse-v1", NULL,
        "Neoverse V1 with 128/256-bit SVE, I8MM and RNG.",
        .init_isar = neoverse_v1, .midr = 0x411fd402, .ctr = 0xb444c004,
        .sve_vq = VQ(1) | VQ(2),
        CACHE_CCIDX(0x82000023, CCIDX(4, 256), CCIDX(4, 256), CCIDX(8, 2048)))

ARM_NAMED(cortex_a710, "cortex-a710", MTE_LIMIT,
        "Cortex-A710 with 128-bit SVE2, BF16, PAuth and BTI.",
        .init_isar = cortex_a710, .midr = 0x412fd471, .ctr = UINT64_C(0x49444c004),
        .sve_vq = VQ(1),
        CACHE_CCIDX(UINT64_C(0x1482000023), CCIDX(4, 256), CCIDX(4, 256), CCIDX(8, 1024)))

ARM_NAMED(neoverse_n2, "neoverse-n2", MTE_LIMIT,
        "Neoverse N2 with 128-bit SVE2, BF16, PAuth, BTI and RNG.",
        .init_isar = neoverse_n2, .midr = 0x410fd493, .ctr = UINT64_C(0x4b444c004),
        .sve_vq = VQ(1),
        CACHE_CCIDX(UINT64_C(0x1482000023), CCIDX(4, 256), CCIDX(4, 256), CCIDX(8, 1024)))

#undef ARM_NAMED

ARM_MODEL(max_v8, "max-v8", "armv8", MTE_LIMIT,
        "Implemented Armv8-A extensions including SVE and matrix multiply.",
        MAX_CPU(max_v8, 0))

ARM_MODEL(max_v9, "max-v9", "armv8", MTE_LIMIT,
        "Extends max-v8 with SVE2, SME2 and FP8.",
        MAX_CPU(max_v9, SME_VQ_MAP))

ARM_MODEL(max, "max", "armv8", MTE_LIMIT,
        "Widest supported A64 instruction set, currently the max-v9 profile.",
        MAX_CPU(max_v9, SME_VQ_MAP))
