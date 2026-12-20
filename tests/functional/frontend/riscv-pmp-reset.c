#include "qemu/osdep.h"
#include "exec/interp-runtime.h"

int qemu_loglevel;
FILE* logfile;

int main(void) {
    /* The embedded decode cache alone can exhaust an 8 MiB stack. */
    static RISCVCPU cpu;
    cpu.cfg.pmp = true;
    cpu.cfg.pmp_regions = MAX_RISCV_PMPS;
    CPURISCVState* env = &cpu.env;
    unsigned last = MAX_RISCV_PMPS - 1;
    pmp_entry_t* entry = &env->pmp_state.pmp[last];

    entry->cfg_reg = PMP_LOCK | PMP_AMATCH | PMP_READ;
    entry->addr_reg = 0x1234;
    env->pmp_state.addr[last] = (pmp_addr_t){.sa = 0x1000, .ea = 0x1fff};
    pmp_priv_t allowed;
    pmp_update_rule_nums(env);
    assert(env->pmp_state.num_rules == 1);
    assert(!pmp_hart_has_privs(env, 0x1000, 4, PMP_WRITE, &allowed, PRV_M));

    cpu.cfg.pmp_regions = 8;
    pmp_update_rule_nums(env);
    assert(!env->pmp_state.num_rules);
    assert(pmp_hart_has_privs(env, 0x1000, 4, PMP_WRITE, &allowed, PRV_M));

    cpu.cfg.pmp_regions = MAX_RISCV_PMPS;
    pmp_update_rule_nums(env);
    pmp_unlock_entries(env);
    assert(entry->cfg_reg == PMP_READ && entry->addr_reg == 0x1234);
    assert(!env->pmp_state.num_rules);
    assert(!env->pmp_state.addr[last].sa && !env->pmp_state.addr[last].ea);
    return 0;
}
