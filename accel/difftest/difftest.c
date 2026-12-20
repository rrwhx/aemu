#define _GNU_SOURCE

#include "qemu/osdep.h"
#include "qemu/emu-utils.h"

#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/mman.h>

#include <elf.h>

#include "qemu/units.h"
#include "cpu.h"
#include "internals.h"
#include "exec/difftest.h"
#include "exec/interp-control.h"
#include "exec/interp-runtime.h"
#include "hw/core/boot-elf.h"
#include "hw/core/machine-boot.h"
#include "migration/checkpoint.h"

#define DUT_TO_REF 0
#define REF_TO_DUT 1

extern uint64_t helper_read_csr(CPULoongArchState* env, int csr_index);

extern const char* const csrnames[];
extern FILE* logfile;

static MachineState* reference_machine;
static CPUArchState* reference_env;

void __attribute__((destructor)) difftest_destroy(void) {
    if (reference_machine) {
        machine_destroy(reference_machine);
        free(reference_machine);
        reference_machine = NULL;
    }
    reference_env = NULL;
}

static bool difftest_load(CPUArchState* env, const DiffConfig* config) {
    int status;
    switch (config->prog_type) {
    case DIFF_PROG_TYPE_ELF: {
        GuestElfImage image;
        BootLayout layout = {.machine = env_cpu(env)->runtime.machine};
        if (!boot_load_elf(&layout, config->elf_path, TARGET_PHYS_MASK, &image)) {
            return false;
        }
        env->pc = image.entry;
        return true;
    }
    case DIFF_PROG_TYPE_CKPT:
        status = restore_checkpoint(env_cpu(env), config->ckpt_dir, config->cpu_option != NULL);
        break;
    default:
        fputs("invalid reference program type\n", stderr);
        return false;
    }
    if (status) {
        fprintf(stderr, "cannot restore reference checkpoint: %s\n", strerror(-status));
        return false;
    }
    return true;
}

static bool difftest_start(size_t ram_size_bytes, const DiffConfig* config, DiffMode mode,
                           const char* model) {
    if (!ram_size_bytes || (mode != DIFF_MODE_CPU && mode != DIFF_MODE_COSIM)) {
        fputs("invalid reference machine configuration\n", stderr);
        return false;
    }
    /* Stage a complete replacement at its final address. A failed load
     * leaves the current reference and all its callbacks intact. */
    MachineState* machine = calloc(1, sizeof(*machine));
    if (!machine) {
        return false;
    }
    machine_init(machine, mode == DIFF_MODE_COSIM ? MACHINE_MODE_COSIM : MACHINE_MODE_DIFF);
    logfile = stderr;
    CPUState* cpu = interp_cpu_create(machine);
    if (!cpu) {
        perror("reference CPU");
        goto fail;
    }
    if (!interp_cpu_configure(cpu, model)) {
        goto fail;
    }
    CPUArchState* env = cpu_env(cpu);
    if (config) {
        if (!board_map_ram(machine, ram_size_bytes)) {
            perror("reference RAM");
            goto fail;
        }
        if (!difftest_load(env, config)) {
            goto fail;
        }
        if (config->has_debugcon &&
            !loongarch_register_debugcon(&machine->io, config->debugcon_base_addr)) {
            perror("register reference debugcon");
            goto fail;
        }
    } else {
        if (!machine_map_ram(machine, 0, ram_size_bytes)) {
            perror("reference RAM");
            goto fail;
        }
        LOONGARCH_CPU(cpu)->tlb_checks |= CPU_CHECK_TLB_MHIT;
    }

    difftest_destroy();
    reference_machine = machine;
    reference_env = env;
    return true;

fail:
    machine_destroy(machine);
    free(machine);
    return false;
}

bool difftest_try_config_init_mode(const DiffConfig* config, DiffMode mode) {
    if (!config || config->ram_size > (SIZE_MAX - SZ_2G) / SZ_1G) {
        fputs("invalid reference RAM size\n", stderr);
        return false;
    }
    uint64_t ram_size = config->ram_size * SZ_1G;
    const char* model = config->cpu_option;
    if (config->prog_type == DIFF_PROG_TYPE_CKPT) {
        EmuOptions opts = {.restore = config->ckpt_dir, .ram_size = ram_size, .ram_size_explicit = ram_size != 0};
        if (!checkpoint_prepare_restore(&opts)) {
            return false;
        }
        ram_size = opts.ram_size;
        if (!model) {
            model = opts.restore_model;
        }
    }
    return difftest_start(ram_size, config, mode, model);
}

void difftest_config_init_mode(DiffConfig* config, DiffMode mode) {
    if (!difftest_try_config_init_mode(config, mode)) {
        exit(EXIT_FAILURE);
    }
}

void difftest_init_mode(size_t ram_size_bytes, DiffMode mode) {
    if (!difftest_start(ram_size_bytes, NULL, mode, NULL)) {
        exit(EXIT_FAILURE);
    }
}

void difftest_exec(uint64_t n) {
    interp_run(env_cpu(reference_env), n, NULL, NULL);
}

static inline void difftest_cpy_helper(void* ref_buf, void* dut_buf, size_t n, bool direction) {
    if (direction == DUT_TO_REF) {
        memcpy(ref_buf, dut_buf, n);
    } else {
        memcpy(dut_buf, ref_buf, n);
    }
}

void difftest_memcpy(uint64_t guest_paddr, void* dut_buf, size_t n, bool direction) {
    CPUState* cpu = env_cpu(reference_env);
    bool ok = direction == DUT_TO_REF ? interp_write_ram(cpu, guest_paddr, dut_buf, n) : interp_read_ram(cpu, guest_paddr, dut_buf, n);
    lsassert(ok);
}

void difftest_gprcpy(void* dut_buf, bool direction) {
    difftest_cpy_helper(reference_env->gpr, dut_buf, sizeof(reference_env->gpr), direction);
    if (direction == DUT_TO_REF) {
        reference_env->gpr[0] = 0;
    }
}

void difftest_gprcpy_idx(int gpr_idx, uint64_t* dut_buf, bool direction) {
    lsassert(gpr_idx >= 0 && gpr_idx <= 31);
    CPUState* cpu = env_cpu(reference_env);
    bool ok = direction == DUT_TO_REF ? interp_write_reg(cpu, gpr_idx, *dut_buf) : interp_read_reg(cpu, gpr_idx, dut_buf);
    lsassert(ok);
}

void difftest_pccpy(uint64_t* dut_buf, bool direction) {
    if (direction == DUT_TO_REF) {
        interp_write_reg(env_cpu(reference_env), INTERP_REG_PC, *dut_buf);
    } else {
        *dut_buf = reference_env->prev_pc;
    }
}

void difftest_insncpy(uint32_t* dut_buf) {
    *dut_buf = reference_env->insn;
}

void difftest_fprcpy(void* dut_buf, bool direction) {
    void* fpr_base_addr = (void*)(&reference_env->fpr);
    size_t fpr_size = sizeof(reference_env->fpr[0]) * 32;

    difftest_cpy_helper(fpr_base_addr, dut_buf, fpr_size, direction);
}

void difftest_fprcpy_idx(int fpr_idx, void* dut_buf, bool direction) {
    assert(fpr_idx >= 0 && fpr_idx <= 31);
    void* fpr_base_addr = (void*)(&reference_env->fpr[fpr_idx]);
    size_t fpr_size = sizeof(reference_env->fpr[0]);

    difftest_cpy_helper(fpr_base_addr, dut_buf, fpr_size, direction);
}

void difftest_cfcpy(void* dut_buf, bool direction) {
    void* cf_base_addr = &reference_env->cf;
    size_t cf_size = sizeof(reference_env->cf[0]) * 8;

    difftest_cpy_helper(cf_base_addr, dut_buf, cf_size, direction);
}

void difftest_cfcpy_idx(int cf_idx, uint8_t* dut_buf, bool direction) {
    assert(cf_idx >= 0 && cf_idx <= 7);

    if (direction == DUT_TO_REF) {
        reference_env->cf[cf_idx] = *dut_buf;
    } else {
        *dut_buf = reference_env->cf[cf_idx];
    }
}

void difftest_fcsr0cpy(uint32_t* dut_buf, bool direction) {
    if (direction == DUT_TO_REF) {
        reference_env->fcsr0 = *dut_buf;
    } else {
        *dut_buf = reference_env->fcsr0;
    }
}

#define CSR_CPY_HELPER(CSR)                          \
    case LOONGARCH_CSR_##CSR:                        \
        csr_base_addr = &(reference_env->CSR_##CSR); \
        break;

void difftest_csrcpy_idx(int csr_idx, uint64_t* dut_buf, uint64_t mask, bool direction) {
    if (direction == REF_TO_DUT) {
        uint64_t csr_value = helper_read_csr(reference_env, csr_idx);
        *dut_buf = (*dut_buf & ~mask) | (csr_value & mask);
        return;
    }

    uint64_t* csr_base_addr;

    switch (csr_idx) {
        CSR_CPY_HELPER(CRMD)
        CSR_CPY_HELPER(PRMD)
        CSR_CPY_HELPER(EUEN)
        CSR_CPY_HELPER(MISC)
        CSR_CPY_HELPER(ECFG)
        CSR_CPY_HELPER(ESTAT)
        CSR_CPY_HELPER(ERA)
        CSR_CPY_HELPER(BADV)
        CSR_CPY_HELPER(BADI)
        CSR_CPY_HELPER(EENTRY)
        CSR_CPY_HELPER(TLBIDX)
        CSR_CPY_HELPER(TLBEHI)
        CSR_CPY_HELPER(TLBELO0)
        CSR_CPY_HELPER(TLBELO1)
        CSR_CPY_HELPER(ASID)
        CSR_CPY_HELPER(PGDL)
        CSR_CPY_HELPER(PGDH)
        CSR_CPY_HELPER(PGD)
        CSR_CPY_HELPER(PWCL)
        CSR_CPY_HELPER(PWCH)
        CSR_CPY_HELPER(STLBPS)
        CSR_CPY_HELPER(RVACFG)
        CSR_CPY_HELPER(CPUID)
        CSR_CPY_HELPER(PRCFG1)
        CSR_CPY_HELPER(PRCFG2)
        CSR_CPY_HELPER(PRCFG3)
    case LOONGARCH_CSR_SAVE(0)... LOONGARCH_CSR_SAVE(15):
        csr_base_addr = &(reference_env->CSR_SAVE[csr_idx - LOONGARCH_CSR_SAVE(0)]);
        break;
        CSR_CPY_HELPER(TID)
        CSR_CPY_HELPER(TCFG)
        CSR_CPY_HELPER(TVAL)
        CSR_CPY_HELPER(CNTC)
        CSR_CPY_HELPER(TICLR)
        CSR_CPY_HELPER(LLBCTL)
        CSR_CPY_HELPER(IMPCTL1)
        CSR_CPY_HELPER(IMPCTL2)
        CSR_CPY_HELPER(TLBRENTRY)
        CSR_CPY_HELPER(TLBRBADV)
        CSR_CPY_HELPER(TLBRERA)
        CSR_CPY_HELPER(TLBRSAVE)
        CSR_CPY_HELPER(TLBRELO0)
        CSR_CPY_HELPER(TLBRELO1)
        CSR_CPY_HELPER(TLBREHI)
        CSR_CPY_HELPER(TLBRPRMD)
        CSR_CPY_HELPER(MERRCTL)
        CSR_CPY_HELPER(MERRINFO1)
        CSR_CPY_HELPER(MERRINFO2)
        CSR_CPY_HELPER(MERRENTRY)
        CSR_CPY_HELPER(MERRERA)
        CSR_CPY_HELPER(MERRSAVE)
        CSR_CPY_HELPER(CTAG)
    case LOONGARCH_CSR_DMW(0)... LOONGARCH_CSR_DMW(3):
        csr_base_addr = &(reference_env->CSR_DMW[csr_idx - LOONGARCH_CSR_DMW(0)]);
        break;
        CSR_CPY_HELPER(DBG)
        CSR_CPY_HELPER(DERA)
        CSR_CPY_HELPER(DSAVE)
    default:
        fprintf(stderr, "NOT IMPLEMENTED %s %x\n", __func__, csr_idx);
        return;
    }

    uint64_t value = (*csr_base_addr & ~mask) | (*dut_buf & mask);
    if (value != *csr_base_addr) {
        *csr_base_addr = value;
        /* External state replacement bypasses the guest CSR write helpers. */
        interp_tlb_flush(env_cpu(reference_env));
    }
}
