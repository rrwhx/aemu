/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_I386_VM86_H
#define AEMU_I386_VM86_H

#include <stdbool.h>
#include <stdint.h>

struct CPUState;
uint64_t linux_user_vm86(struct CPUState* cpu, unsigned op, uint32_t addr,
                         uint32_t resume_pc, bool legacy);
bool linux_user_vm86_trap(struct CPUState* cpu, unsigned vector);
void linux_user_vm86_leave(struct CPUState* cpu, unsigned status);

#endif
