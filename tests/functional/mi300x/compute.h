#ifndef AEMU_TEST_MI300X_COMPUTE_H
#define AEMU_TEST_MI300X_COMPUTE_H

/* One gfx942 wave adds seven to each of 64 input dwords. Its kernarg
 * segment holds two GPU addresses, input followed by output.
 * llvm-mc -triple=amdgcn-amd-amdhsa -mcpu=gfx942 */
static const uint32_t add7_code[] = {
    0xc00a0100,
    0x00000000, /* s_load_dwordx4 s[4:7], s[0:1], 0 */
    0xbf8cc07f, /* s_waitcnt lgkmcnt(0) */
    0x24020082, /* v_lshlrev_b32 v1, 2, v0 */
    0xdc508000,
    0x02040001, /* global_load_dword v2, v1, s[4:5] */
    0xbf8c0f70, /* s_waitcnt vmcnt(0) */
    0x68040487, /* v_add_u32 v2, 7, v2 */
    0xdc708000,
    0x00060201, /* global_store_dword v1, v2, s[6:7] */
    0xbf810000, /* s_endpgm */
};

#define PKT3(op, n) (0xc0000002u | (((n) - 2) << 16) | ((op) << 8))
#define GPU_DWORDS(value) (uint32_t)(value), (uint32_t)((uint64_t)(value) >> 32)

/* PM4 SET_SH_REG packets set the workgroup size, entry address (in units
 * of 256 bytes), resource registers and argument pointer before dispatch. */
#define ADD7_DISPATCH(entry, args)                      \
    PKT3(0x76, 5), 0x207, 64, 1, 1,                     \
        PKT3(0x76, 4), 0x20c, GPU_DWORDS((entry) >> 8), \
        PKT3(0x76, 4), 0x212, 0x00af0040, 0x84,         \
        PKT3(0x76, 4), 0x240, GPU_DWORDS(args),         \
        PKT3(0x15, 5), 1, 1, 1, 1

#endif
