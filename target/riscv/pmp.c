/*
 * QEMU RISC-V PMP (Physical Memory Protection)
 *
 * Author: Daire McNamara, daire.mcnamara@emdalo.com
 *         Ivan Griffin, ivan.griffin@emdalo.com
 *
 * This provides a RISC-V Physical Memory Protection implementation
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2 or later, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "exec/interp-runtime.h"

static bool pmp_write_cfg(CPURISCVState *env, uint32_t addr_index,
                          uint8_t val);
static uint8_t pmp_read_cfg(CPURISCVState *env, uint32_t addr_index);

/*
 * Accessor method to extract address matching type 'a field' from cfg reg
 */
static inline uint8_t pmp_get_a_field(uint8_t cfg)
{
    uint8_t a = cfg >> 3;
    return a & 0x3;
}

/*
 * Check whether a PMP is locked or not.
 */
static inline int pmp_is_locked(CPURISCVState *env, uint32_t pmp_index)
{
    /* mseccfg.RLB is set */
    if (MSECCFG_RLB_ISSET(env)) {
        return 0;
    }

    if (env->pmp_state.pmp[pmp_index].cfg_reg & PMP_LOCK) {
        return 1;
    }

    return 0;
}

/*
 * Count the number of active rules.
 */
uint32_t pmp_get_num_rules(CPURISCVState *env)
{
    return env->pmp_state.num_rules;
}

/*
 * Accessor to get the cfg reg for a specific PMP/HART
 */
static inline uint8_t pmp_read_cfg(CPURISCVState *env, uint32_t pmp_index)
{
    if (pmp_index < riscv_cpu_cfg(env)->pmp_regions) {
        return env->pmp_state.pmp[pmp_index].cfg_reg;
    }

    return 0;
}


/*
 * Accessor to set the cfg reg for a specific PMP/HART
 * Bounds checks and relevant lock bit.
 */
static bool pmp_write_cfg(CPURISCVState *env, uint32_t pmp_index, uint8_t val)
{
    if (pmp_index < riscv_cpu_cfg(env)->pmp_regions) {
        bool locked = true;

        if (riscv_cpu_cfg(env)->ext_smepmp) {
            /* mseccfg.RLB is set */
            if (MSECCFG_RLB_ISSET(env)) {
                locked = false;
            }

            /* mseccfg.MML is not set */
            if (!MSECCFG_MML_ISSET(env) && !pmp_is_locked(env, pmp_index)) {
                locked = false;
            }

            /* mseccfg.MML is set */
            if (MSECCFG_MML_ISSET(env)) {
                /* not adding execute bit */
                if ((val & PMP_LOCK) != 0 && (val & PMP_EXEC) != PMP_EXEC) {
                    locked = false;
                }
                /* shared region and not adding X bit */
                if ((val & PMP_LOCK) != PMP_LOCK &&
                    (val & 0x7) != (PMP_WRITE | PMP_EXEC)) {
                    locked = false;
                }
            }
        } else {
            if (!pmp_is_locked(env, pmp_index)) {
                locked = false;
            }
        }

        if (locked) {
            qemu_log_mask(LOG_GUEST_ERROR, "ignoring pmpcfg write - locked\n");
        } else if (env->pmp_state.pmp[pmp_index].cfg_reg != val) {
            /* If !mseccfg.MML then ignore writes with encoding RW=01 */
            if ((val & PMP_WRITE) && !(val & PMP_READ) &&
                !MSECCFG_MML_ISSET(env)) {
                return false;
            }
            env->pmp_state.pmp[pmp_index].cfg_reg = val;
            pmp_update_rule_addr(env, pmp_index);
            return true;
        }
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ignoring pmpcfg write - out of bounds\n");
    }

    return false;
}

void pmp_unlock_entries(CPURISCVState *env)
{
    uint32_t pmp_num = riscv_cpu_cfg(env)->pmp_regions;
    int i;

    for (i = 0; i < pmp_num; i++) {
        env->pmp_state.pmp[i].cfg_reg &= ~(PMP_LOCK | PMP_AMATCH);
    }

    /*
     * addr[] and num_rules are derived from the pmpaddr and pmpcfg write
     * paths and are not recomputed at reset. Clear them here so they
     * cannot disagree with the architectural fields cleared above.
     */
    memset(env->pmp_state.addr, 0, sizeof(env->pmp_state.addr));
    env->pmp_state.num_rules = 0;
}

static void pmp_decode_napot(hwaddr a, hwaddr *sa, hwaddr *ea)
{
    /*
     * aaaa...aaa0   8-byte NAPOT range
     * aaaa...aa01   16-byte NAPOT range
     * aaaa...a011   32-byte NAPOT range
     * ...
     * aa01...1111   2^XLEN-byte NAPOT range
     * a011...1111   2^(XLEN+1)-byte NAPOT range
     * 0111...1111   2^(XLEN+2)-byte NAPOT range
     * 1111...1111   Reserved
     */
    a = (a << 2) | 0x3;
    *sa = a & (a + 1);
    *ea = a | (a + 1);
}

void pmp_update_rule_addr(CPURISCVState *env, uint32_t pmp_index)
{
    uint8_t this_cfg = env->pmp_state.pmp[pmp_index].cfg_reg;
    target_ulong this_addr = env->pmp_state.pmp[pmp_index].addr_reg;
    target_ulong prev_addr = 0u;
    hwaddr sa = 0u;
    hwaddr ea = 0u;

    if (pmp_index >= 1u) {
        prev_addr = env->pmp_state.pmp[pmp_index - 1].addr_reg;
    }

    switch (pmp_get_a_field(this_cfg)) {
    case PMP_AMATCH_OFF:
        sa = 0u;
        ea = -1;
        break;

    case PMP_AMATCH_TOR: {
        sa = prev_addr << 2;
        hwaddr top = this_addr << 2;
        if (top > sa) {
            ea = top - 1;
        } else {
            /* An empty TOR range matches no byte. */
            sa = 1;
            ea = 0;
        }
        break;
    }

    case PMP_AMATCH_NA4:
        sa = this_addr << 2; /* shift up from [xx:0] to [xx+2:2] */
        ea = (sa + 4u) - 1u;
        break;

    case PMP_AMATCH_NAPOT:
        pmp_decode_napot(this_addr, &sa, &ea);
        break;

    default:
        sa = 0u;
        ea = 0u;
        break;
    }

    env->pmp_state.addr[pmp_index].sa = sa;
    env->pmp_state.addr[pmp_index].ea = ea;
}

void pmp_update_rule_nums(CPURISCVState *env)
{
    int i;

    env->pmp_state.num_rules = 0;
    for (i = 0; i < riscv_cpu_cfg(env)->pmp_regions; i++) {
        const uint8_t a_field =
            pmp_get_a_field(env->pmp_state.pmp[i].cfg_reg);
        if (PMP_AMATCH_OFF != a_field) {
            env->pmp_state.num_rules++;
        }
    }
}

/*
 * Check if the address has required RWX privs when no PMP entry is matched.
 */
static bool pmp_hart_has_privs_default(CPURISCVState *env, pmp_priv_t privs,
                                       pmp_priv_t *allowed_privs,
                                       target_ulong mode)
{
    bool ret;

    if (MSECCFG_MMWP_ISSET(env)) {
        /*
         * The Machine Mode Whitelist Policy (mseccfg.MMWP) is set
         * so we default to deny all, even for M-mode.
         */
        *allowed_privs = 0;
        return false;
    } else if (MSECCFG_MML_ISSET(env)) {
        /*
         * The Machine Mode Lockdown (mseccfg.MML) bit is set
         * so we can only execute code in M-mode with an applicable
         * rule. Other modes are disabled.
         */
        if (mode == PRV_M && !(privs & PMP_EXEC)) {
            ret = true;
            *allowed_privs = PMP_READ | PMP_WRITE;
        } else {
            ret = false;
            *allowed_privs = 0;
        }

        return ret;
    }

    if (!riscv_cpu_cfg(env)->pmp || (mode == PRV_M)) {
        /*
         * Privileged spec v1.10 states if HW doesn't implement any PMP entry
         * or no PMP entry matches an M-Mode access, the access succeeds.
         */
        ret = true;
        *allowed_privs = PMP_READ | PMP_WRITE | PMP_EXEC;
    } else {
        /* With PMP implemented, unmatched S-mode and U-mode accesses fail. */
        ret = false;
        *allowed_privs = 0;
    }

    return ret;
}


/*
 * Public Interface
 */

/* PMP priority is the index of the first enabled entry matching any byte. */
static int pmp_first_match(CPURISCVState *env, hwaddr start, hwaddr end)
{
    if (!pmp_get_num_rules(env)) {
        return -1;
    }
    for (int i = 0; i < riscv_cpu_cfg(env)->pmp_regions; i++) {
        uint8_t cfg = env->pmp_state.pmp[i].cfg_reg;
        hwaddr first = env->pmp_state.addr[i].sa;
        hwaddr last = env->pmp_state.addr[i].ea;
        if (pmp_get_a_field(cfg) != PMP_AMATCH_OFF &&
            first <= last && start <= last && end >= first) {
            return i;
        }
    }
    return -1;
}

static bool pmp_covers(CPURISCVState *env, int index, hwaddr start, hwaddr end)
{
    return start >= env->pmp_state.addr[index].sa && end <= env->pmp_state.addr[index].ea;
}

bool pmp_hart_has_privs(CPURISCVState *env, hwaddr addr,
                        target_ulong size, pmp_priv_t privs,
                        pmp_priv_t *allowed_privs, target_ulong mode)
{
    g_assert(size);
    if (size - 1 > UINT64_MAX - addr) {
        *allowed_privs = 0;
        return false;
    }
    hwaddr end = addr + size - 1;
    int i = pmp_first_match(env, addr, end);
    if (i < 0) {
        return pmp_hart_has_privs_default(env, privs, allowed_privs, mode);
    }
    uint8_t cfg = env->pmp_state.pmp[i].cfg_reg;
    /* The first entry that matches any byte must cover the entire access. */
    if (!pmp_covers(env, i, addr, end)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "pmp violation - access is partially inside\n");
        *allowed_privs = 0;
        return false;
    }

    /*
     * Convert the PMP permissions to match the truth table in the
     * Smepmp spec.
     */
    const uint8_t smepmp_operation =
        ((cfg & PMP_LOCK) >> 4) | ((cfg & PMP_READ) << 2) |
        (cfg & PMP_WRITE) | ((cfg & PMP_EXEC) >> 2);

    if (!MSECCFG_MML_ISSET(env)) {
        /*
         * If mseccfg.MML Bit is not set, do pmp priv check
         * This will always apply to regular PMP.
         */
        *allowed_privs = PMP_READ | PMP_WRITE | PMP_EXEC;
        if ((mode != PRV_M) || pmp_is_locked(env, i)) {
            *allowed_privs &= cfg;
        }
    } else {
        /*
         * If mseccfg.MML Bit set, do the enhanced pmp priv check
         */
        if (mode == PRV_M) {
            switch (smepmp_operation) {
            case 0:
            case 1:
            case 4:
            case 5:
            case 6:
            case 7:
            case 8:
                *allowed_privs = 0;
                break;
            case 2:
            case 3:
            case 14:
                *allowed_privs = PMP_READ | PMP_WRITE;
                break;
            case 9:
            case 10:
                *allowed_privs = PMP_EXEC;
                break;
            case 11:
            case 13:
                *allowed_privs = PMP_READ | PMP_EXEC;
                break;
            case 12:
            case 15:
                *allowed_privs = PMP_READ;
                break;
            default:
                g_assert_not_reached();
            }
        } else {
            switch (smepmp_operation) {
            case 0:
            case 8:
            case 9:
            case 12:
            case 13:
            case 14:
                *allowed_privs = 0;
                break;
            case 1:
            case 10:
            case 11:
                *allowed_privs = PMP_EXEC;
                break;
            case 2:
            case 4:
            case 15:
                *allowed_privs = PMP_READ;
                break;
            case 3:
            case 6:
                *allowed_privs = PMP_READ | PMP_WRITE;
                break;
            case 5:
                *allowed_privs = PMP_READ | PMP_EXEC;
                break;
            case 7:
                *allowed_privs = PMP_READ | PMP_WRITE | PMP_EXEC;
                break;
            default:
                g_assert_not_reached();
            }
        }
    }

    /*
     * If matching address range was found, the protection bits
     * defined with PMP must be used. We shouldn't fallback on
     * finding default privileges.
     */
    return (privs & *allowed_privs) == privs;
}

/*
 * Handle a write to a pmpcfg CSR
 */
void pmpcfg_csr_write(CPURISCVState *env, uint32_t reg_index,
                      target_ulong val)
{
    int i;
    uint8_t cfg_val;
    int pmpcfg_nums = 2 << riscv_cpu_mxl(env);
    bool modified = false;

    // trace_pmpcfg_csr_write(env->mhartid, reg_index, val);

    for (i = 0; i < pmpcfg_nums; i++) {
        cfg_val = (val >> 8 * i)  & 0xff;
        modified |= pmp_write_cfg(env, (reg_index * 4) + i, cfg_val);
    }

    /* If PMP permission of any addr has been changed, flush TLB pages. */
    if (modified) {
        pmp_update_rule_nums(env);
        interp_tlb_flush(env_cpu(env));
    }
}


/*
 * Handle a read from a pmpcfg CSR
 */
target_ulong pmpcfg_csr_read(CPURISCVState *env, uint32_t reg_index)
{
    int i;
    target_ulong cfg_val = 0;
    target_ulong val = 0;
    int pmpcfg_nums = 2 << riscv_cpu_mxl(env);

    for (i = 0; i < pmpcfg_nums; i++) {
        val = pmp_read_cfg(env, (reg_index * 4) + i);
        cfg_val |= (val << (i * 8));
    }
    // trace_pmpcfg_csr_read(env->mhartid, reg_index, cfg_val);

    return cfg_val;
}


/*
 * Handle a write to a pmpaddr CSR
 */
void pmpaddr_csr_write(CPURISCVState *env, uint32_t addr_index,
                       target_ulong val)
{
    // trace_pmpaddr_csr_write(env->mhartid, addr_index, val);
    bool is_next_cfg_tor = false;

    if (addr_index < riscv_cpu_cfg(env)->pmp_regions) {
        /*
         * In TOR mode, need to check the lock bit of the next pmp
         * (if there is a next).
         */
        if (addr_index + 1 < riscv_cpu_cfg(env)->pmp_regions) {
            uint8_t pmp_cfg = env->pmp_state.pmp[addr_index + 1].cfg_reg;
            is_next_cfg_tor = PMP_AMATCH_TOR == pmp_get_a_field(pmp_cfg);

            if (pmp_cfg & PMP_LOCK && is_next_cfg_tor) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "ignoring pmpaddr write - pmpcfg + 1 locked\n");
                return;
            }
        }

        if (!pmp_is_locked(env, addr_index)) {
            if (env->pmp_state.pmp[addr_index].addr_reg != val) {
                env->pmp_state.pmp[addr_index].addr_reg = val;
                pmp_update_rule_addr(env, addr_index);
                if (is_next_cfg_tor) {
                    pmp_update_rule_addr(env, addr_index + 1);
                }
                interp_tlb_flush(env_cpu(env));
            }
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ignoring pmpaddr write - locked\n");
        }
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ignoring pmpaddr write - out of bounds\n");
    }
}


/*
 * Handle a read from a pmpaddr CSR
 */
target_ulong pmpaddr_csr_read(CPURISCVState *env, uint32_t addr_index)
{
    target_ulong val = 0;

    if (addr_index < riscv_cpu_cfg(env)->pmp_regions) {
        val = env->pmp_state.pmp[addr_index].addr_reg;
        // trace_pmpaddr_csr_read(env->mhartid, addr_index, val);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ignoring pmpaddr read - out of bounds\n");
    }

    return val;
}

/*
 * Handle a write to a mseccfg CSR
 */
void mseccfg_csr_write(CPURISCVState *env, target_ulong val)
{
    int i;

    // trace_mseccfg_csr_write(env->mhartid, val);

    /* RLB cannot be enabled if it's already 0 and if any regions are locked */
    if (!MSECCFG_RLB_ISSET(env)) {
        for (i = 0; i < riscv_cpu_cfg(env)->pmp_regions; i++) {
            if (pmp_is_locked(env, i)) {
                val &= ~MSECCFG_RLB;
                break;
            }
        }
    }

    if (riscv_cpu_cfg(env)->ext_smepmp) {
        /* Sticky bits */
        val |= (env->mseccfg & (MSECCFG_MMWP | MSECCFG_MML));
        if ((val ^ env->mseccfg) & (MSECCFG_MMWP | MSECCFG_MML)) {
            interp_tlb_flush(env_cpu(env));
        }
    } else {
        val &= ~(MSECCFG_MMWP | MSECCFG_MML | MSECCFG_RLB);
    }

    /* M-mode forward cfi to be enabled if cfi extension is implemented */
    if (!env_archcpu(env)->cfg.ext_zicfilp) {
        val &= ~MSECCFG_MLPE;
    }

    if (!riscv_cpu_cfg(env)->ext_zkr) {
        val &= ~(MSECCFG_SSEED | MSECCFG_USEED);
    }
    if (!riscv_cpu_cfg(env)->ext_smmpm || get_field(val, MSECCFG_PMM) == 1) {
        val = (val & ~MSECCFG_PMM) | (env->mseccfg & MSECCFG_PMM);
    }
    env->mseccfg = val;
}

/*
 * Handle a read from a mseccfg CSR
 */
target_ulong mseccfg_csr_read(CPURISCVState *env)
{
    // trace_mseccfg_csr_read(env->mhartid, env->mseccfg);
    return env->mseccfg;
}

/* The first intersecting rule must cover the whole page before caching it.
 * Without a matching rule, the default privileges are uniform. */
bool pmp_can_cache_page(CPURISCVState *env, hwaddr page)
{
    if (!riscv_cpu_cfg(env)->pmp) {
        return true;
    }
    hwaddr end = page + TARGET_PAGE_SIZE - 1;
    int i = pmp_first_match(env, page, end);
    return i < 0 || pmp_covers(env, i, page, end);
}

/*
 * Convert PMP privilege to TLB page privilege.
 */
int pmp_priv_to_page_prot(pmp_priv_t pmp_priv)
{
    int prot = 0;

    if (pmp_priv & PMP_READ) {
        prot |= PAGE_READ;
    }
    if (pmp_priv & PMP_WRITE) {
        prot |= PAGE_WRITE;
    }
    if (pmp_priv & PMP_EXEC) {
        prot |= PAGE_EXEC;
    }

    return prot;
}
