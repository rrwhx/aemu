#ifndef AEMU_MONITOR_H
#define AEMU_MONITOR_H

#include "exec/interp-control.h"

struct EmuOptions;
int monitor_run(CPUState* cpu, const struct EmuOptions* opts);

#endif
