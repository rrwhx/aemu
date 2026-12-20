#ifndef AEMU_INTERP_EXEC_LOOP_H
#define AEMU_INTERP_EXEC_LOOP_H

#include "exec/interp-control.h"
#include "exec/stats.h"
#include "exec/decode-stats.h"

#include <stdint.h>

#ifndef CONFIG_USER_ONLY
InterpStopReason interp_poll_events(CPUState* cpu);
#endif

#if defined(CONFIG_STAT) && !defined(CONFIG_DIFF)
__attribute__((visibility("hidden"))) void exec_stats_start(const uint64_t* icount, const DecodeStats* decode);
__attribute__((visibility("hidden"))) void exec_stats_finish(void);
#else
static inline void exec_stats_start(const uint64_t* icount, const DecodeStats* decode) {
    (void)icount;
    (void)decode;
}
static inline void exec_stats_finish(void) {
}
#endif

#endif
