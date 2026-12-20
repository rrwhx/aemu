#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "exec/interp-control.h"
#include "exec/memory-access.h"
#include "exec/system-memory.h"
#include "internals.h"

static void check_table_reads(CPULoongArchState* env) {
    const uint64_t page = 4096;
    const uint64_t hole = 2 * page;
    const uint64_t entry = 0x12345078;
    MachineState machine = {0};
    CPUState* cpu = env_cpu(env);
    cpu->runtime.machine = &machine;
    assert(machine_reserve_memory(&machine, 3 * page));
    assert(machine_map_ram_range(&machine, 0, 0, hole, MEMORY_RAM));

    uint64_t base = page;
    hwaddr address;
    stq_le_p(machine_ram_ptr(&machine, page, sizeof(entry)), entry);
    assert(loongarch_lddir(env, &base, 1, true, &address) && base == entry && address == page);
    assert(loongarch_ldpte(env, page, false, &address) == TLBRET_MATCH &&
           env->CSR_TLBRELO0 == entry);
    assert(!loongarch_pte_ptr(env, hole - sizeof(uint32_t), false));
    base = hole;
    assert(!loongarch_lddir(env, &base, 1, true, &address) && base == hole && address == hole);
    assert(loongarch_ldpte(env, hole, false, &address) == TLBRET_PTW_FAULT && address == hole);
    assert(env->CSR_TLBRELO0 == entry);

    /* A failed hardware walk must leave the guest's refill registers intact. */
    env->CSR_CRMD = FIELD_DP64(env->CSR_CRMD, CSR_CRMD, DA, 0);
    env->CSR_CRMD = FIELD_DP64(env->CSR_CRMD, CSR_CRMD, PG, 1);
    env->CSR_PGDL = hole;
    env->CSR_TLBRBADV = 0x1234;
    env->CSR_TLBRELO1 = 0x4321;
    cpu_env(cpu)->hardware_ptw = true;
    int prot;
    int result = get_physical_address(env, &address, &prot, 0, MMU_DATA_LOAD, MMU_KERNEL_IDX);
    assert(result == TLBRET_PTW_FAULT && address == hole);
    assert(env->CSR_TLBRBADV == 0x1234 && env->CSR_TLBRELO0 == entry &&
           env->CSR_TLBRELO1 == 0x4321);

    /* A rejected page size must leave the PTEs and refill CSRs intact. */
    env->CSR_PGDL = page;
    env->CSR_PWCL = FIELD_DP64(0, CSR_PWCL, PTWIDTH, 1);
    env->CSR_STLBPS = FIELD_DP64(0, CSR_STLBPS, PS, 14);
    uint8_t* ptes = machine_ram_ptr(&machine, page, 2 * sizeof(uint64_t));
    uint64_t pte = FIELD_DP64(0, TLBENTRY, P, 1);
    pte = FIELD_DP64(pte, TLBENTRY, W, 1);
    stq_le_p(ptes, pte);
    stq_le_p(ptes + sizeof(pte), pte);
    assert(get_physical_address(env, &address, &prot, page, MMU_DATA_STORE,
                                MMU_KERNEL_IDX) == TLBRET_INVALID);
    assert(ldq_le_p(ptes) == pte && ldq_le_p(ptes + sizeof(pte)) == pte);
    assert(env->CSR_TLBRBADV == 0x1234 && env->CSR_TLBRELO0 == entry &&
           env->CSR_TLBRELO1 == 0x4321);

    /* The walked page size selects the odd PTE even with a different STLBPS. */
    env->CSR_PWCL = FIELD_DP64(env->CSR_PWCL, CSR_PWCL, PTBASE, 12);
    assert(get_physical_address(env, &address, &prot, page, MMU_DATA_STORE,
                                MMU_KERNEL_IDX) == TLBRET_MATCH);
    assert(address == 0 && (prot & PAGE_WRITE));
    assert(ldq_le_p(ptes) == pte && FIELD_EX64(ldq_le_p(ptes + sizeof(pte)), TLBENTRY, D));
    assert(env->CSR_TLBRBADV == 0x1234 && env->CSR_TLBRELO0 == entry &&
           env->CSR_TLBRELO1 == 0x4321);

    machine_destroy(&machine);
    cpu->runtime.machine = NULL;
}

static void fill_entry(CPULoongArchState* env, unsigned index) {
    env->CSR_TLBIDX = FIELD_DP64(0, CSR_TLBIDX, PS, 12);
    env->CSR_STLBPS = FIELD_DP64(0, CSR_STLBPS, PS, 12);
    env->CSR_TLBEHI = (uint64_t)index << 13;
    env->CSR_TLBELO0 = FIELD_DP64(0, TLBENTRY, V, 1);
    env->CSR_TLBELO1 = env->CSR_TLBELO0;
    helper_tlbfill(env);
}

static void check_tlb_randomness(CPULoongArchState* first, CPULoongArchState* second) {
    assert(check_ps(first, 12) && check_ps(second, 12));
    for (unsigned i = 0; i < 16; i++) {
        fill_entry(first, i);
    }
    int slot;
    assert(loongarch_tlb_search(first, 0, &slot));
    LoongArchTLB expected[LOONGARCH_TLB_MAX];
    memcpy(expected, first->tlb, sizeof(expected));
    for (unsigned i = 0; i < 16; i++) {
        fill_entry(first, i + 16);
        fill_entry(second, i);
    }
    assert(memcmp(expected, second->tlb, sizeof(expected)) == 0);
}

static void check_wide_store(CPULoongArchState* env) {
    const uint64_t page = 4096, va = 0x400000;
    MachineState machine = {0};
    CPUState* cpu = env_cpu(env);
    cpu->runtime.machine = &machine;
    assert(machine_map_ram(&machine, 0, 3 * page));
    const uint64_t addr = va + page - 4;
    uint8_t* first = machine_ram_ptr(&machine, page - 4, 4);
    uint8_t* second = machine_ram_ptr(&machine, 2 * page, 28);
    memset(first, 0xaa, 4);
    memset(second, 0xbb, 28);

    env->CSR_CRMD = FIELD_DP64(env->CSR_CRMD, CSR_CRMD, DA, 0);
    env->CSR_CRMD = FIELD_DP64(env->CSR_CRMD, CSR_CRMD, PG, 1);
    env->CSR_STLBPS = FIELD_DP64(0, CSR_STLBPS, PS, 12);
    env->CSR_TLBIDX = FIELD_DP64(0, CSR_TLBIDX, PS, 12);
    env->CSR_TLBEHI = va;
    env->CSR_TLBELO0 = FIELD_DP64(0, TLBENTRY, V, 1);
    env->CSR_TLBELO0 = FIELD_DP64(env->CSR_TLBELO0, TLBENTRY, D, 1);
    env->CSR_TLBELO1 = FIELD_DP64(2 * page, TLBENTRY, V, 1);
    helper_tlbfill(env);

    uint64_t words[4];
    memset(words, 0x55, sizeof(words));
    if (!sigsetjmp(cpu->runtime.trap, 0)) {
        interp_store_words(env_cpu(env), addr, words, sizeof(words));
        abort();
    }
    assert(cpu->exception_index == EXCCODE_PME && env->CSR_BADV == va + page);
    for (unsigned i = 0; i < 4; i++) {
        assert(first[i] == 0xaa);
    }
    for (unsigned i = 0; i < 28; i++) {
        assert(second[i] == 0xbb);
    }

    helper_invtlb_page_asid_or_g(env, 0, va + page);
    env->CSR_TLBELO1 = FIELD_DP64(env->CSR_TLBELO1, TLBENTRY, D, 1);
    helper_tlbfill(env);
    interp_store_words(env_cpu(env), addr, words, sizeof(words));
    uint64_t loaded[4];
    interp_load_words(env_cpu(env), addr, loaded, sizeof(loaded));
    assert(memcmp(words, loaded, sizeof(words)) == 0);
    machine_destroy(&machine);
    cpu->runtime.machine = NULL;
}

static void check_addressing_mode(CPUState* cpu) {
    CPULoongArchState* env = cpu_env(cpu);
    MachineState machine = {.mode = MACHINE_MODE_DIFF, .cpu = cpu};
    cpu->runtime.machine = &machine;
    assert(machine_map_ram(&machine, 0, 3 * EXEC_PAGE_SIZE));
    uint8_t* direct = machine_ram_ptr(&machine, 0, 1);
    uint8_t* paged = machine_ram_ptr(&machine, 2 * EXEC_PAGE_SIZE, 1);
    *direct = 11;
    *paged = 22;

    env->CSR_CRMD = R_CSR_CRMD_DA_MASK;
    memset(env->CSR_DMW, 0, sizeof(env->CSR_DMW));
    env->CSR_STLBPS = FIELD_DP64(0, CSR_STLBPS, PS, 12);
    env->CSR_TLBIDX = FIELD_DP64(0, CSR_TLBIDX, PS, 12);
    env->CSR_TLBEHI = 0;
    env->CSR_TLBELO0 = FIELD_DP64(2 * EXEC_PAGE_SIZE, TLBENTRY, V, 1);
    env->CSR_TLBELO1 = env->CSR_TLBELO0;
    helper_tlbfill(env);
    assert(cpu_ld(cpu, 0, 1) == 11);
    assert(interp_fetch_mapping(cpu, 0, 4).host == direct);

    stl_le_p(direct + 4, 0x04000024); /* csrwr r4, CRMD */
    stl_le_p(paged + 8, 0x04000024);  /* swap the old CRMD back */
    env->pc = 4;
    env->gpr[4] = R_CSR_CRMD_PG_MASK;
    assert(interp_run(cpu, 1, NULL, NULL).pc == 8);
    assert(interp_fetch_mapping(cpu, 0, 4).host == paged);
    assert(cpu_ld(cpu, 0, 1) == 22);
    assert(interp_run(cpu, 1, NULL, NULL).pc == 12);
    machine.cpu = NULL;
    assert(cpu_ld(cpu, 0, 1) == 11);
    assert(interp_fetch_mapping(cpu, 0, 4).host == direct);
    machine_destroy(&machine);
    cpu->runtime.machine = NULL;
}

static CPUState* create_4k_cpu(void) {
    CPUState* cpu = interp_cpu_create(NULL);
    assert(cpu && interp_cpu_configure(cpu, "la464"));
    return cpu;
}

int main(void) {
    CPUState* first = create_4k_cpu();
    CPUState* second = create_4k_cpu();
    check_tlb_randomness(cpu_env(first), cpu_env(second));
    interp_cpu_destroy(first);
    interp_cpu_destroy(second);

    CPUState* walker = create_4k_cpu();
    check_table_reads(cpu_env(walker));
    interp_cpu_destroy(walker);

    CPUState* modes = create_4k_cpu();
    check_addressing_mode(modes);
    interp_cpu_destroy(modes);

    CPUState* memory = create_4k_cpu();
    check_wide_store(cpu_env(memory));
    interp_cpu_destroy(memory);
    return 0;
}
