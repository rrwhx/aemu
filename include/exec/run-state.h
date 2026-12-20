#ifndef AEMU_INTERP_RUN_STATE_H
#define AEMU_INTERP_RUN_STATE_H

#include "aemu/core.h"
#include "exec/stop.h"
#include "exec/decode-stats.h"
#include "exec/insn-stats.h"

#include <setjmp.h>
#include "hw/core/clock.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef CONFIG_USER_ONLY
#include "exec/code-page.h"
#include "linux-user/interp.h"

enum { USER_PAGE_SLOTS = 16 };

typedef struct LinuxUserState {
    struct LinuxUserMemory* memory;
    struct LinuxSignalState* signals;
#if defined(TARGET_I386) || defined(TARGET_X86_64)
    uint64_t* ldt;
#endif
#ifdef TARGET_I386
    struct LinuxVM86* vm86;
#endif
    LinuxUserFault fault;
    char* interp_prefix;
    char* exec_path; /* Resolved main ELF path, independent of PT_INTERP. */
    uint64_t brk, brk_min;
    CachedPage fetch;
    CachedPage data[USER_PAGE_SLOTS];
    LinuxSyscallFrame syscall;
    IcountConfig icount;
    uint64_t sleep_ns; /* Time spent in guest sleeps, separate from retirement. */
    bool setting_signal_frame;
} LinuxUserState;
#else
#include "exec/soft-tlb.h"
#include "hw/core/timer.h"
#endif

enum { INTERP_HISTORY_SIZE = 16 };

typedef struct InterpHistory {
    struct {
        uint64_t pc, icount;
    } entries[INTERP_HISTORY_SIZE];
    uint64_t count;
} InterpHistory;

/* Count logical accesses once, even when a slow path splits a transfer.
 * Keep the runtime layout independent of statistics collection. */
typedef struct InterpCounters {
    uint64_t split_fetches;
    uint64_t code_hits, code_misses, data_hits, data_misses;
    uint64_t mmio_reads, mmio_writes;
    uint64_t interrupts, exceptions, syscalls;
} InterpCounters;

typedef struct MachineState MachineState;

typedef struct InterpRuntime {
    uint64_t icount;
    DecodeStats decode_stats;
    uint64_t next_event_icount; /* Instruction boundary for the next machine event check. */
    MachineState* machine;
    sigjmp_buf trap;
    InterpStopReason stop;
    uint64_t stop_detail;
    bool halted;
    bool external_irq; /* Current output level of the board interrupt controller. */
#ifdef CONFIG_USER_ONLY
    LinuxUserState user;
#else
    SoftTLB tlb;
    GuestTimer timer; /* Architecturally owned CPU timer. */
#endif
    AemuCoreException exception;
    /* Keep the CPU layout identical for tools built without plugin hooks. */
    struct InterpPlugin* plugin;
    InterpCounters counters;
    /* Keep offsets stable for reference tools built without CONFIG_STAT. */
    InsnCounters insn_counters;
    InterpHistory history; /* Optional Monitor diagnostics, never checkpointed. */
} InterpRuntime;

static inline void interp_record_exception(InterpRuntime* runtime, AemuCoreExceptionSource source,
                                           uint64_t code, AemuCoreAddressSpace space, uint64_t address) {
    runtime->exception.source = source;
    runtime->exception.code = code;
    runtime->exception.address_space = space;
    runtime->exception.address = address;
}

/* Only normal return from interp_step retires an instruction. A target
 * that has entered a fault handler must resume through the run loop. */
static inline _Noreturn void interp_abort_insn(InterpRuntime* runtime) {
    siglongjmp(runtime->trap, 1);
}

static inline _Noreturn void interp_stop(InterpRuntime* runtime, InterpStopReason reason,
                                         uint64_t detail) {
    runtime->stop = reason;
    runtime->stop_detail = detail;
    interp_abort_insn(runtime);
}

#endif
