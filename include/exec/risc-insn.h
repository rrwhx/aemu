#ifndef AEMU_EXEC_RISC_INSN_H
#define AEMU_EXEC_RISC_INSN_H

#include "exec/interp-runtime.h"
#include "exec/stats.h"

/* These decodetree handlers operate directly on the architectural
 * environment. Only control-flow instructions need the successor PC. */
typedef struct InterpInsnContext {
    CPUArchState* env;
    uint64_t next_pc;
} InterpInsnContext;

static inline DecodedInsn* record_word(CPUState* cpu, uint64_t pc, uint32_t bits) {
    CPUArchState* env = cpu_env(cpu);
    env->insn = bits;
#ifdef CONFIG_DIFF
    env->prev_pc = pc;
#endif
    return decoded_insn_slot(env_archcpu(env)->decode_cache, pc);
}

static inline uint64_t finish_word(InterpInsnContext* ctx) {
    return ctx->next_pc;
}

/* Most generated handlers only need the architectural registers. */
#define DECODE_ENV_REPLAY(name, type, execute) \
    DECODE_REPLAY_CONTEXT(name, type, execute, ((InterpInsnContext*)ctx)->env)

static inline bool interp_branch(InterpInsnContext* ctx, bool taken, uint64_t target) {
    INSN_COUNT(ctx->env, COUNTER_INST_BRANCH);
    if (taken) {
        ctx->next_pc = target;
    }
    return true;
}

#define GPR_INSN_IF(name, enabled, result)                \
    bool trans_##name(DisasContext* env, arg_##name* a) { \
        if (!(enabled)) {                                 \
            return false;                                 \
        }                                                 \
        WRITE_RD(result);                                 \
        return true;                                      \
    }

#define GPR_INSN(name, result) GPR_INSN_IF(name, true, result)

/* A direct branch has no writeback. Keep address formation target-specific. */
#define BRANCH_INSN(name, taken, target)                       \
    bool trans_##name(InterpInsnContext* ctx, arg_##name* a) { \
        DisasContext* env = ctx->env;                          \
        return interp_branch(ctx, (taken), (target));          \
    }

#endif
