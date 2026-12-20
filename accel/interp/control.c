#include "qemu/osdep.h"
#include "exec/interp-control.h"
#include "exec/code-page.h"
#include "exec/interp-runtime.h"
#include "hw/core/machine.h"
#include "exec/target.h"

#include "exec/interp-memory.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/uaccess.h"
#endif

uint64_t interp_cpu_pc(const CPUState* cpu) {
    return interp_current_pc(cpu);
}

uint64_t interp_cpu_icount(const CPUState* cpu) {
    return cpu->runtime.icount;
}

InterpRunResult interp_run(CPUState* cpu, uint64_t budget,
                           InterpStopCheck check, void* opaque) {
    if (!budget) {
        cpu->runtime.stop = INTERP_STOP_BUDGET;
        cpu->runtime.exception.source = AEMU_CORE_EXCEPTION_NONE;
        return (InterpRunResult){.pc = interp_cpu_pc(cpu), .stop = INTERP_STOP_BUDGET};
    }
    bool embedded = machine_is_core(interp_cpu_machine(cpu));
    uint64_t start = interp_cpu_icount(cpu);
    InterpStopReason stop = interp_run_until(cpu, budget, check, opaque);
    uint64_t pc = interp_cpu_pc(cpu);
    if (cpu->runtime.exception.source != AEMU_CORE_EXCEPTION_NONE) {
        cpu->runtime.exception.resume_pc = pc;
    }
#ifdef CONFIG_USER_ONLY
    if (stop == INTERP_STOP_SYSCALL) {
        cpu->runtime.user.syscall.resume_pc = pc;
    }
#endif
    return (InterpRunResult){
        .instructions = interp_cpu_icount(cpu) - start,
        .pc = pc,
        .detail = embedded || stop == INTERP_STOP_EXIT || stop == INTERP_STOP_SIGNAL ||
                          stop == INTERP_STOP_FAULT
                      ? cpu->runtime.stop_detail
                      : 0,
        .stop = stop,
    };
}

void interp_dump_history(CPUState* cpu, FILE* out) {
    const InterpHistory* h = &cpu->runtime.history;
    if (!h->count) {
        fputs("No instruction history. Use -d history to record PCs.\n", out);
        return;
    }
    fputs("Recent PCs (bytes from current mappings):\n", out);
    uint64_t first = h->count - MIN(h->count, INTERP_HISTORY_SIZE);
    for (uint64_t i = first; i < h->count; i++) {
        unsigned slot = i % INTERP_HISTORY_SIZE;
        uint64_t pc = h->entries[slot].pc, count = h->entries[slot].icount;
        uint64_t next = i + 1 == h->count ? cpu->runtime.icount : h->entries[(i + 1) % INTERP_HISTORY_SIZE].icount;
        fprintf(out, "  #%" PRIu64 " pc=0x%" PRIx64 "%s", count, pc,
                count == next ? " [trap]" : "");
#if defined(TARGET_I386) || defined(TARGET_X86_64)
        pc = x86_code_address(cpu_env(cpu), pc);
        unsigned limit = X86_MAX_INSN_BYTES;
#else
        unsigned limit = 4;
#endif
        for (unsigned j = 0; j < limit && pc <= UINT64_MAX - j; j++) {
            uint8_t byte;
            if (!interp_read_virtual(cpu, pc + j, &byte, 1)) {
                break;
            }
            fprintf(out, " %02x", byte);
        }
        fputc('\n', out);
    }
}

static uint8_t* memory_ptr(CPUState* cpu, uint64_t address, size_t size, bool write) {
    MachineState* machine = interp_cpu_machine(cpu);
    return machine ? machine_memory_ptr(machine, address, size, write) : NULL;
}

bool interp_read_ram(CPUState* cpu, uint64_t address, void* buffer, size_t size) {
    const uint8_t* host = memory_ptr(cpu, address, size, false);
    if (!host || (size && !buffer)) {
        return false;
    }
    if (size) {
        memcpy(buffer, host, size);
    }
    return true;
}

bool interp_write_ram(CPUState* cpu, uint64_t address, const void* buffer, size_t size) {
    uint8_t* host = memory_ptr(cpu, address, size, true);
    if (!host || (size && !buffer)) {
        return false;
    }
    if (size) {
        memcpy(host, buffer, size);
    }
    return true;
}

void interp_invalidate_memory(CPUState* cpu) {
    interp_tlb_flush(cpu);
}

bool interp_read_virtual(CPUState* cpu, uint64_t address, void* buffer, size_t size) {
    if (!size) {
        return true;
    }
    if (!buffer || size - 1 > UINT64_MAX - address) {
        return false;
    }
#ifdef CONFIG_USER_ONLY
    if (machine_is_core(interp_cpu_machine(cpu))) {
        return interp_read_ram(cpu, address, buffer, size);
    }
    return copy_from_user(cpu, buffer, address, size);
#else
    uint8_t* output = buffer;
    while (size) {
        uint64_t physical;
        size_t chunk = MIN(size, exec_page_remaining(address));
        if (!interp_probe_read(cpu, address, &physical) ||
            !interp_read_ram(cpu, physical, output, chunk)) {
            return false;
        }
        size -= chunk;
        address += chunk;
        output += chunk;
    }
    return true;
#endif
}

#if !defined(CONFIG_USER_ONLY) && !defined(TARGET_LOONGARCH64)
void interp_dump_tlb(CPUState* cpu, FILE* out) {
    static const char* const access_names[] = {"read", "write", "fetch"};
    fputs("Cached virtual to physical translations\n", out);
    const SoftTLB* tlb = &cpu->runtime.tlb;
    for (unsigned slot = 0; slot < SOFT_TLB_SLOTS; slot++) {
        const SoftTLBEntry* entry = &tlb->entries[slot];
        if (entry->generation != tlb->generation) {
            continue;
        }
        for (unsigned access = 0; access < MMU_ACCESS_COUNT; access++) {
            if (entry->permissions & (1u << access)) {
                fprintf(out, "%s 0x%" PRIx64 " -> 0x%" PRIx64 "\n",
                        access_names[access], entry->vpage, entry->page.physical);
            }
        }
    }
}
#endif
