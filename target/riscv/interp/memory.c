#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/memory-access.h"
#ifndef CONFIG_USER_ONLY
#include "hw/core/machine.h"
#endif

#ifndef CONFIG_USER_ONLY
uint64_t interp_mmio_fault(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                           MMUAccessType access) {
    CPUArchState* env = cpu_env(cpu);
    env->badaddr = va;
    if (access == MMU_INST_FETCH) {
        riscv_raise_exception(env, RISCV_EXCP_INST_ACCESS_FAULT, 0);
    }
    riscv_raise_exception(env, access == MMU_DATA_STORE ? RISCV_EXCP_STORE_AMO_ACCESS_FAULT : RISCV_EXCP_LOAD_ACCESS_FAULT, 0);
}
#endif
