#include "aemu/mi300x.h"

/* Assembled for gfx942 with llvm-mc. Each lane loads a column fragment
 * of A and a row fragment of B. D is returned in groups of four rows. */
static const uint32_t mi_kernel[] __attribute__((aligned(256))) = {
    0xc00a0100, 0x00000000, /* s_load_dwordx4 s[4:7], s[0:1], 0 */
    0xc0060080, 0x00000010, /* s_load_dwordx2 s[2:3], s[0:1], 16 */
    0x24020082,             /* v_lshlrev_b32 v1, 2, v0 */
    0xbf8cc07f,             /* s_waitcnt lgkmcnt(0) */
    0xdc508000, 0x02040001, /* global_load_dword v2, v1, s[4:5] */
    0xdc508000, 0x03060001, /* global_load_dword v3, v1, s[6:7] */
    0x24020084,             /* v_lshlrev_b32 v1, 4, v0 */
    0xbf8c0f70,             /* s_waitcnt vmcnt(0) */
    0xd3c50004, 0x02020702, /* v_mfma_f32_16x16x4_f32 v[4:7], v2, v3, 0 */
    0xbf800008,             /* s_nop 8 */
    0xdc7c8000, 0x00020401, /* global_store_dwordx4 v1, v[4:7], s[2:3] */
    0xbf810000,             /* s_endpgm */
};

/* Two wavefronts exchange their elements through the local data share.
 * The first wave adds 7 to its first 32 lanes. The second skips the add. */
static const uint32_t mi_exchange[] __attribute__((aligned(256))) = {
    0xc0060080, 0x00000000, /* s_load_dwordx2 s[2:3], s[0:1], 0 */
    0x24020082,             /* v_lshlrev_b32 v1, 2, v0 */
    0x7d9800a0,             /* v_cmp_gt_u32 vcc, 32, v0 */
    0xbe84206a,             /* s_and_saveexec_b64 s[4:5], vcc */
    0xbf880001,             /* s_cbranch_execz 1 */
    0x68000087,             /* v_add_u32 v0, 7, v0 */
    0xbefe0104,             /* s_mov_b64 exec, s[4:5] */
    0xd81a0000, 0x00000001, /* ds_write_b32 v1, v0 */
    0xbf8cc07f,             /* s_waitcnt lgkmcnt(0) */
    0xbf8a0000,             /* s_barrier */
    0x2a0402ff, 0x00000100, /* v_xor_b32 v2, 0x100, v1 */
    0xd86c0000, 0x03000002, /* ds_read_b32 v3, v2 */
    0xbf8cc07f,             /* s_waitcnt lgkmcnt(0) */
    0xdc708000, 0x00020301, /* global_store_dword v1, v3, s[2:3] */
    0xbf810000,             /* s_endpgm */
};

/* gfx942 FNUZ encodes 1.0 as 0x40 in both formats. Multiply an all-ones
 * matrix, then reuse three results for conversion and packing checks. */
static _Alignas(256) const uint32_t mi_fp8[] = {
    0xc0060080, 0x00000010, /* s_load_dwordx2 s[2:3], s[0:1], 16 */
    0x24020084,             /* v_lshlrev_b32 v1, 4, v0 */
    0x7e0402ff, 0x40404040, /* v_mov_b32 v2, 0x40404040 */
    0x7e060302,             /* v_mov_b32 v3, v2 */
    0xd3f20004, 0x02020502, /* v_mfma_f32_16x16x32_fp8_bf8 v[4:7], v[2:3], v[2:3], 0 */
    0xbf800008,             /* s_nop 8 */
    0x7e0aa902,             /* v_cvt_f32_fp8 v5, v2 */
    0x7e0cab03,             /* v_cvt_f32_bf8 v6, v3 */
    0xd2a20007, 0x0001eaf2, /* v_cvt_pk_fp8_f32 v7, 1.0, -2.0 */
    0xd2a34007, 0x0001eaf2, /* v_cvt_pk_bf8_f32 v7, 1.0, -2.0 op_sel:[0,0,1] */
    0xbf8cc07f,             /* s_waitcnt lgkmcnt(0) */
    0xdc7c8000, 0x00020401, /* global_store_dwordx4 v1, v[4:7], s[2:3] */
    0xbf810000,             /* s_endpgm */
};
