#ifndef AEMU_EXEC_INSN_STATS_H
#define AEMU_EXEC_INSN_STATS_H

#include <stdint.h>

/* These counters describe the interpreter, not architectural PMU registers. */
#if defined(TARGET_LOONGARCH64)
#define TARGET_INSN_COUNTERS(X) \
    X(COUNTER_INST_BRANCH)      \
    X(COUNTER_INST_FP)          \
    X(COUNTER_INST_LSX)         \
    X(COUNTER_INST_LASX)        \
    X(COUNTER_INST_LBT)
#elif defined(TARGET_RISCV64)
#define TARGET_INSN_COUNTERS(X) \
    X(COUNTER_INST_BRANCH)      \
    X(COUNTER_INST_FP)          \
    X(COUNTER_INST_VEC)
#else
#define TARGET_INSN_COUNTERS(X)
#endif

#define INSN_COUNTERS(X)            \
    X(COUNTER_INST)                 \
    X(COUNTER_INST_LOAD)            \
    X(COUNTER_INST_STORE)           \
    TARGET_INSN_COUNTERS(X)         \
    X(COUNTER_INST_CROSS_PAGE_LOAD) \
    X(COUNTER_INST_CROSS_PAGE_STORE)

#define COUNTER_INDEX(event) event,
enum { INSN_COUNTERS(COUNTER_INDEX) COUNTER_MAX };
#undef COUNTER_INDEX

enum { INSN_PRIVILEGES = 4 };
typedef uint64_t InsnCounters[INSN_PRIVILEGES][COUNTER_MAX];

static inline uint64_t insn_count_total(const InsnCounters counters, unsigned event) {
    uint64_t total = 0;
    for (unsigned i = 0; i < INSN_PRIVILEGES; i++) {
        total += counters[i][event];
    }
    return total;
}

#ifdef CONFIG_USER_ONLY
#define STAT_PRIVILEGE(env) 0
#else
#define STAT_PRIVILEGE(env) interp_privilege(env)
#endif

#endif
