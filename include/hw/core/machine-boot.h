#ifndef AEMU_MACHINE_BOOT_H
#define AEMU_MACHINE_BOOT_H

#include "hw/core/machine.h"
#include "qemu/emu-options.h"

/* Linux 7.3.9 registers default RAID and XOR implementations before
 * benchmarking them. Skip trace map construction, never its sync point. */
#define LINUX_CMDLINE(board)                                                           \
    board " initcall_blacklist=trace_eval_init,raid6_select_algo,calibrate_xor_blocks" \
          " pty.legacy_count=0"

static inline const char* boot_cmdline(const EmuOptions* opts) {
    return opts->append ? opts->append : machine_class.default_cmdline;
}

bool board_map_ram(MachineState* machine, uint64_t size);
bool board_realize(MachineState* machine, const EmuOptions* opts);

#endif
