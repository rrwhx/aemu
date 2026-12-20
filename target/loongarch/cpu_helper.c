/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * LoongArch CPU helpers for qemu
 *
 * Copyright (c) 2024 Loongson Technology Corporation Limited
 *
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "cpu.h"
#include "internals.h"
#include "cpu-csr.h"

static int loongarch_map_tlb_entry(CPULoongArchState *env, hwaddr *physical,
                                   int *prot, target_ulong address,
                                   int access_type, int index, int mmu_idx)
{
    LoongArchTLB *tlb = &env->tlb[index];
    uint64_t plv = mmu_idx;
    uint64_t tlb_entry, tlb_ppn;
    uint8_t tlb_ps, n, tlb_v, tlb_d, tlb_w, tlb_plv, tlb_nx, tlb_nr, tlb_rplv;

    if (index >= LOONGARCH_STLB) {
        tlb_ps = FIELD_EX64(tlb->tlb_misc, TLB_MISC, PS);
    } else {
        tlb_ps = FIELD_EX64(env->CSR_STLBPS, CSR_STLBPS, PS);
    }
    n = (address >> tlb_ps) & 0x1;/* Odd or even */

    tlb_entry = n ? tlb->tlb_entry1 : tlb->tlb_entry0;
    tlb_v = FIELD_EX64(tlb_entry, TLBENTRY, V);
    tlb_d = FIELD_EX64(tlb_entry, TLBENTRY, D);
    tlb_w = FIELD_EX64(tlb_entry, TLBENTRY, W);
    tlb_plv = FIELD_EX64(tlb_entry, TLBENTRY, PLV);
    if (is_la64(env)) {
        tlb_ppn = FIELD_EX64(tlb_entry, TLBENTRY_64, PPN);
        tlb_nx = FIELD_EX64(tlb_entry, TLBENTRY_64, NX);
        tlb_nr = FIELD_EX64(tlb_entry, TLBENTRY_64, NR);
        tlb_rplv = FIELD_EX64(tlb_entry, TLBENTRY_64, RPLV);
    } else {
        tlb_ppn = FIELD_EX64(tlb_entry, TLBENTRY_32, PPN);
        tlb_nx = 0;
        tlb_nr = 0;
        tlb_rplv = 0;
    }

    /* Remove sw bit between bit12 -- bit PS*/
    tlb_ppn = tlb_ppn & ~(((0x1UL << (tlb_ps - 12)) -1));

    if (enable_hw_ptw(env) && access_type == MMU_DATA_STORE && tlb_w && !tlb_d) {
        return TLBRET_PTW_SET_D;
    }

    /* Check access rights */
    if (!tlb_v) {
        return TLBRET_INVALID;
    }

    if (access_type == MMU_INST_FETCH && tlb_nx) {
        return TLBRET_XI;
    }

    if (access_type == MMU_DATA_LOAD && tlb_nr) {
        return TLBRET_RI;
    }

    if (((tlb_rplv == 0) && (plv > tlb_plv)) ||
        ((tlb_rplv == 1) && (plv != tlb_plv))) {
        return TLBRET_PE;
    }

    if ((access_type == MMU_DATA_STORE) && !tlb_d) {
        return TLBRET_DIRTY;
    }

    *physical = (tlb_ppn << R_TLBENTRY_64_PPN_SHIFT) |
                (address & MAKE_64BIT_MASK(0, tlb_ps));
    *prot = tlb_nr ? 0 : PAGE_READ;
    if (tlb_d) {
        *prot |= PAGE_WRITE;
    }
    if (!tlb_nx) {
        *prot |= PAGE_EXEC;
    }
    return TLBRET_MATCH;
}

/*
 * One tlb entry holds an adjacent odd/even pair, the vpn is the
 * content of the virtual page number divided by 2. So the
 * compare vpn is bit[47:15] for 16KiB page. while the vppn
 * field in tlb entry contains bit[47:13], so need adjust.
 * virt_vpn = vaddr[47:13]
 */
bool loongarch_tlb_search(CPULoongArchState *env, target_ulong vaddr,
                          int *index)
{
    LoongArchTLB *tlb;
    uint16_t csr_asid, tlb_asid, stlb_idx;
    uint8_t tlb_e, tlb_ps, tlb_g, stlb_ps;
    int i, compare_shift;
    uint64_t vpn, tlb_vppn;

    csr_asid = FIELD_EX64(env->CSR_ASID, CSR_ASID, ASID);
    stlb_ps = FIELD_EX64(env->CSR_STLBPS, CSR_STLBPS, PS);
    vpn = (vaddr & TARGET_VIRT_MASK) >> (stlb_ps + 1);
    stlb_idx = vpn & 0xff; /* VA[25:15] <==> TLBIDX.index for 16KiB Page */
    compare_shift = stlb_ps + 1 - R_TLB_MISC_VPPN_SHIFT;

    bool hit_stlb = false;
    bool hit_mtlb = false;

    /* Search STLB */
    for (i = 0; i < 8; ++i) {
        tlb = &env->tlb[i * 256 + stlb_idx];
        tlb_e = FIELD_EX64(tlb->tlb_misc, TLB_MISC, E);
        if (tlb_e) {
            tlb_vppn = FIELD_EX64(tlb->tlb_misc, TLB_MISC, VPPN);
            tlb_asid = FIELD_EX64(tlb->tlb_misc, TLB_MISC, ASID);
            tlb_g = FIELD_EX64(tlb->tlb_misc, TLB_MISC, G);

            if ((tlb_g == 1 || tlb_asid == csr_asid) &&
                (vpn == (tlb_vppn >> compare_shift))) {
                *index = i * 256 + stlb_idx;
                if (check_level_mask(env, CPU_CHECK_TLB_MHIT)) {
                    lsassertm(!hit_stlb, "stlb multi-hit\n");
                    hit_stlb = true;
                } else {
                    return true;
                }
            }
        }
    }

    /* Search MTLB */
    for (i = LOONGARCH_STLB; i < LOONGARCH_TLB_MAX; ++i) {
        tlb = &env->tlb[i];
        tlb_e = FIELD_EX64(tlb->tlb_misc, TLB_MISC, E);
        if (tlb_e) {
            tlb_vppn = FIELD_EX64(tlb->tlb_misc, TLB_MISC, VPPN);
            tlb_ps = FIELD_EX64(tlb->tlb_misc, TLB_MISC, PS);
            tlb_asid = FIELD_EX64(tlb->tlb_misc, TLB_MISC, ASID);
            tlb_g = FIELD_EX64(tlb->tlb_misc, TLB_MISC, G);
            compare_shift = tlb_ps + 1 - R_TLB_MISC_VPPN_SHIFT;
            vpn = (vaddr & TARGET_VIRT_MASK) >> (tlb_ps + 1);
            if ((tlb_g == 1 || tlb_asid == csr_asid) &&
                (vpn == (tlb_vppn >> compare_shift))) {
                *index = i;
                if (check_level_mask(env, CPU_CHECK_TLB_MHIT)) {
                    lsassertm(!hit_stlb, "mtlb multi-hit with stlb\n");
                    lsassertm(!hit_mtlb, "mtlb multi-hit\n");
                    hit_mtlb = true;
                } else {
                    return true;
                }
            }
        }
    }
    return hit_stlb | hit_mtlb;
}

static bool update_pte_flags(CPULoongArchState *env, uint64_t *csr_tlbrelo,
                             hwaddr pte_addr, MMUAccessType access_type)
{
    bool p = FIELD_EX64(*csr_tlbrelo, TLBENTRY, P);
    bool v = FIELD_EX64(*csr_tlbrelo, TLBENTRY, V);
    bool w = FIELD_EX64(*csr_tlbrelo, TLBENTRY, W);
    bool d = FIELD_EX64(*csr_tlbrelo, TLBENTRY, D);

    bool write_d = false;
    bool write_v = p && !v;

    *csr_tlbrelo = FIELD_DP64(*csr_tlbrelo, TLBENTRY, V, p);
    if (access_type == MMU_DATA_STORE && w && !d) {
        *csr_tlbrelo = FIELD_DP64(*csr_tlbrelo, TLBENTRY, D, 1);
        write_d = true;
    }

    if (!write_v && !write_d) {
        return true;
    }
    uint8_t *host = loongarch_pte_ptr(env, pte_addr, true);
    if (!host) {
        return false;
    }
    uint64_t pte = ldq_le_p(host);
    if (write_v) {
        pte = FIELD_DP64(pte, TLBENTRY, V, 1);
    }
    if (write_d) {
        pte = FIELD_DP64(pte, TLBENTRY, D, 1);
    }

    stq_le_p(host, pte);
    return true;
}

static int loongarch_refill_address(CPULoongArchState *env, hwaddr *physical, int *prot,
                                    target_ulong address, MMUAccessType access_type, int mmu_idx)
{
    uint64_t saved_tlbrera = env->CSR_TLBRERA;
    uint64_t saved_tlbrbadv = env->CSR_TLBRBADV;
    uint64_t saved_tlbrehi = env->CSR_TLBREHI;
    uint64_t saved_tlbrelo0 = env->CSR_TLBRELO0;
    uint64_t saved_tlbrelo1 = env->CSR_TLBRELO1;

    env->CSR_TLBRERA = FIELD_DP64(env->CSR_TLBRERA, CSR_TLBRERA, ISTLBR, 1);
    env->CSR_TLBRBADV = address;
    if (is_la64(env)) {
        env->CSR_TLBREHI = FIELD_DP64(env->CSR_TLBREHI, CSR_TLBREHI_64,
                                      VPPN, extract64(address, 13, 35));
    } else {
        env->CSR_TLBREHI = FIELD_DP64(env->CSR_TLBREHI, CSR_TLBREHI_32,
                                      VPPN, extract64(address, 13, 19));
    }

    uint64_t pt_base = (address >> 63) ? env->CSR_PGDH : env->CSR_PGDL;
    hwaddr dir_addr = 0, pte0_addr = 0, pte1_addr = 0, huge_addr = 0;
    bool huge = false;
    int result = TLBRET_PTW_FAULT;
    for (int level = 4; level >= 1; level--) {
        uint64_t dir_base, dir_width;
        get_dir_base_width(env, &dir_base, &dir_width, level);
        if (!dir_width) {
            continue;
        }
        if (!loongarch_lddir(env, &pt_base, level, true, &dir_addr)) {
            *physical = dir_addr;
            goto restore;
        }
        if (!huge && FIELD_EX64(pt_base, TLBENTRY, HUGE)) {
            huge_addr = dir_addr;
            huge = true;
        }
    }

    result = loongarch_ldpte(env, pt_base, false, &pte0_addr);
    if (result != TLBRET_MATCH) {
        *physical = pte0_addr;
        goto restore;
    }
    result = loongarch_ldpte(env, pt_base, true, &pte1_addr);
    if (result != TLBRET_MATCH) {
        *physical = pte1_addr;
        goto restore;
    }

    int index = loongarch_tlbfill_index(env);
    if (index < 0) {
        result = TLBRET_INVALID;
        goto restore;
    }

    unsigned page_shift = FIELD_EX64(env->CSR_TLBREHI, CSR_TLBREHI, PS);
    bool odd = (address >> page_shift) & 1;
    if (huge) {
        if (!update_pte_flags(env, &env->CSR_TLBRELO0, huge_addr, access_type) ||
            !update_pte_flags(env, &env->CSR_TLBRELO1, huge_addr, access_type)) {
            *physical = huge_addr;
            goto restore;
        }
    } else {
        hwaddr pte_addr = odd ? pte1_addr : pte0_addr;
        uint64_t *tlbrelo = odd ? &env->CSR_TLBRELO1 : &env->CSR_TLBRELO0;
        if (!update_pte_flags(env, tlbrelo, pte_addr, access_type)) {
            *physical = pte_addr;
            goto restore;
        }
    }
    env->CSR_TLBRELO0 = FIELD_DP64(env->CSR_TLBRELO0, TLBENTRY, V,
                                   FIELD_EX64(env->CSR_TLBRELO0, TLBENTRY, P));
    env->CSR_TLBRELO1 = FIELD_DP64(env->CSR_TLBRELO1, TLBENTRY, V,
                                   FIELD_EX64(env->CSR_TLBRELO1, TLBENTRY, P));

    /* An existing entry may have hit with D clear. Replace it on refill. */
    helper_invtlb_page_asid_or_g(env, env->CSR_ASID, address);

    if (!loongarch_write_tlb_entry(env, index)) {
        result = TLBRET_INVALID;
        goto restore;
    }

    /* Use the result of this walk directly, as in QEMU's hardware refill. */
    result = loongarch_map_tlb_entry(env, physical, prot, address, access_type, index, mmu_idx);
    if (result == TLBRET_PTW_SET_D) {
        result = TLBRET_DIRTY;
    }
    qemu_log_mask(CPU_LOG_INT, "%s: TLBRERA 0x%lx\n", __func__, env->CSR_TLBRERA);
    if (qemu_loglevel_mask(CPU_LOG_PTW)) {
        qemu_log("PTW: address=0x%lx, is_odd_page=%d,is_huge=%d,CSR_TLBREHI=0x%lx,"
                 "CSR_TLBRELO0=0x%lx,CSR_TLBRELO1=0x%lx,",
                 address, odd, huge, env->CSR_TLBREHI, env->CSR_TLBRELO0, env->CSR_TLBRELO1);
        qemu_log("pte0_phys_addr=0x%lx,pte1_phys_addr=0x%lx,huge_phys_addr=0x%lx\n",
                 pte0_addr, pte1_addr, huge_addr);
    }

restore:
    env->CSR_TLBRERA = saved_tlbrera;
    env->CSR_TLBRBADV = saved_tlbrbadv;
    env->CSR_TLBREHI = saved_tlbrehi;
    env->CSR_TLBRELO0 = saved_tlbrelo0;
    env->CSR_TLBRELO1 = saved_tlbrelo1;
    return result;
}

static int loongarch_map_address(CPULoongArchState *env, hwaddr *physical, int *prot,
                                 target_ulong address, MMUAccessType access_type, int mmu_idx)
{
    int index;
    if (loongarch_tlb_search(env, address, &index)) {
        int result = loongarch_map_tlb_entry(env, physical, prot, address,
                                             access_type, index, mmu_idx);
        if (result != TLBRET_PTW_SET_D) {
            return result;
        }
    } else if (!enable_hw_ptw(env)) {
        return TLBRET_NOMATCH;
    }

    return loongarch_refill_address(env, physical, prot, address, access_type, mmu_idx);
}

static hwaddr dmw_va2pa(CPULoongArchState *env, target_ulong va,
                        target_ulong dmw)
{
    if (is_la64(env)) {
        return va & TARGET_VIRT_MASK;
    } else {
        uint32_t pseg = FIELD_EX32(dmw, CSR_DMW_32, PSEG);
        return (va & MAKE_64BIT_MASK(0, R_CSR_DMW_32_VSEG_SHIFT)) | \
            (pseg << R_CSR_DMW_32_VSEG_SHIFT);
    }
}

int get_physical_address(CPULoongArchState *env, hwaddr *physical,
                         int *prot, target_ulong address,
                         MMUAccessType access_type, int mmu_idx)
{
    int user_mode = mmu_idx == MMU_USER_IDX;
    int kernel_mode = mmu_idx == MMU_KERNEL_IDX;
    uint32_t plv, base_c, base_v;
    int64_t addr_high;
    uint8_t da = FIELD_EX64(env->CSR_CRMD, CSR_CRMD, DA);
    uint8_t pg = FIELD_EX64(env->CSR_CRMD, CSR_CRMD, PG);

    /* Check PG and DA */
    if (da & !pg) {
        *physical = address & TARGET_PHYS_MASK;
        *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return TLBRET_MATCH;
    }

    plv = kernel_mode | (user_mode << R_CSR_DMW_PLV3_SHIFT);
    if (is_la64(env)) {
        base_v = address >> R_CSR_DMW_64_VSEG_SHIFT;
    } else {
        base_v = address >> R_CSR_DMW_32_VSEG_SHIFT;
    }
    /* Check direct map window */
    for (int i = 0; i < 4; i++) {
        if (is_la64(env)) {
            base_c = FIELD_EX64(env->CSR_DMW[i], CSR_DMW_64, VSEG);
        } else {
            base_c = FIELD_EX64(env->CSR_DMW[i], CSR_DMW_32, VSEG);
        }
        if ((plv & env->CSR_DMW[i]) && (base_c == base_v)) {
            *physical = dmw_va2pa(env, address, env->CSR_DMW[i]);
            *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
            return TLBRET_MATCH;
        }
    }

    /* Check valid extension */
    addr_high = sextract64(address, TARGET_VIRT_ADDR_SPACE_BITS, 16);
    if (!(addr_high == 0 || addr_high == -1)) {
        return TLBRET_BADADDR;
    }

    /* Mapped address */
    return loongarch_map_address(env, physical, prot, address,
                                 access_type, mmu_idx);
}

hwaddr loongarch_cpu_get_phys_page_debug(CPUState *cs, vaddr addr)
{
    CPULoongArchState *env = cpu_env(cs);
    hwaddr phys_addr;
    int prot;

    if (get_physical_address(env, &phys_addr, &prot, addr, MMU_DATA_LOAD,
                             cpu_mmu_index(cs, false)) != 0) {
        return -1;
    }
    return phys_addr;
}
