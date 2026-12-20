#include "qemu/osdep.h"
#include "cpu.h"
#include "internals.h"
#include "monitor.h"

#ifndef CONFIG_USER_ONLY
static void show_tlb_entrylo(FILE* out, uint64_t entry, bool is_la64) {
    bool v = FIELD_EX64(entry, TLBENTRY, V);
    bool d = FIELD_EX64(entry, TLBENTRY, D);
    uint32_t plv = FIELD_EX64(entry, TLBENTRY, PLV);
    uint32_t mat = FIELD_EX64(entry, TLBENTRY, MAT);
    bool nx = FIELD_EX64(entry, TLBENTRY_64, NX);
    bool nr = FIELD_EX64(entry, TLBENTRY_64, NR);
    uint32_t rplv = FIELD_EX64(entry, TLBENTRY_64, RPLV);
    uint64_t ppn = is_la64 ? FIELD_EX64(entry, TLBENTRY_64, PPN) : FIELD_EX64(entry, TLBENTRY_32, PPN);

    if (is_la64) {
        fprintf(out, "V=%d\tD=%d\tPLV=%d\tMAT=%d\tNX=%d\tNR=%d\tRPLV=%d\tPPN=0x%lx ",
                v, d, plv, mat, nx, nr, rplv, ppn);
    } else {
        fprintf(out, "V=%d\tD=%d\tPLV=%d\tMAT=%d\tPPN=0x%lx ", v, d, plv, mat, ppn);
    }
}

void interp_dump_tlb(CPUState* cpu, FILE* out) {
    CPULoongArchState* env = cpu_env(cpu);
    uint64_t stlb_ps = FIELD_EX64(env->CSR_STLBPS, CSR_STLBPS, PS);
    fprintf(out, "STLBPS.PS=0x%lx\n", stlb_ps);
    for (int i = 0; i < LOONGARCH_TLB_MAX; i++) {
        if (!FIELD_EX64(env->tlb[i].tlb_misc, TLB_MISC, E)) {
            continue;
        }
        uint64_t asid = FIELD_EX64(env->tlb[i].tlb_misc, TLB_MISC, ASID);
        bool g = FIELD_EX64(env->tlb[i].tlb_misc, TLB_MISC, G);
        uint64_t vppn = FIELD_EX64(env->tlb[i].tlb_misc, TLB_MISC, VPPN);
        uint64_t ps = FIELD_EX64(env->tlb[i].tlb_misc, TLB_MISC, PS);
        bool la64 = is_la64(env);
        fprintf(out, "TLB(%d-bit arch) idx=%d:\tHI.ASID=0x%lx\tHI.G=%d\tHI.VPPN=0X%lx\tHI.PS=0x%lx \t\n\tLO0:\t",
                la64 ? 64 : 32, i, asid, g, vppn, ps);
        show_tlb_entrylo(out, env->tlb[i].tlb_entry0, la64);
        fprintf(out, "\n\tLO1:\t");
        show_tlb_entrylo(out, env->tlb[i].tlb_entry1, la64);
        fprintf(out, "\n");
    }
}
#else
void interp_dump_tlb(CPUState* cpu, FILE* out) {
    fputs("Linux-user has no guest TLB.\n", out);
}
#endif
