#include "cpu.h"

/* Port I/O is privileged in Linux user mode. */
uint32_t x86_in(CPUState* cpu, unsigned port, unsigned size) {
    cpu_fault(cpu, "user mode IN on port %#x (%u bytes)", port, size);
}

void x86_out(CPUState* cpu, unsigned port, unsigned size, uint32_t value) {
    cpu_fault(cpu, "user mode OUT on port %#x (%u bytes, %#x)", port, size, value);
}
