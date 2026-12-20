#ifndef AEMU_EXEC_PLUGIN_H
#define AEMU_EXEC_PLUGIN_H

/* Keep the probe out of reference builds. Clang records __has_include
 * in dependency files even on the right of a false && expression. */
#ifndef CONFIG_DIFF
#if __has_include("config-aemu-plugin.h")
#include "config-aemu-plugin.h"
#endif
#endif

#ifdef CONFIG_PLUGIN
#include "plugins/aemu-plugin.h"
typedef struct CPUState CPUState;

bool interp_plugin_open(CPUState* cpu, const char* spec);
void interp_plugin_close(CPUState* cpu);
bool interp_plugin_begin(CPUState* cpu);
void interp_plugin_suspend(void);
void interp_plugin_end(CPUState* cpu, bool retired);

/* Test before evaluating arguments, especially 128-bit data and GPR values.
 * Operand helpers do not all carry a CPU pointer. */
enum {
    PLUGIN_CODE = 1 << 0,
    PLUGIN_GPR = 1 << 1,
    PLUGIN_MEMORY = 1 << 2,
    PLUGIN_ATOMIC = 1 << 3,
    PLUGIN_SYSCALL = 1 << 4,
    PLUGIN_SYSCALL_RET = 1 << 5,
    PLUGIN_WORD = 1 << 6,
};
extern __thread unsigned interp_plugin_events;

void plugin_word(uint64_t pc, uint32_t word, unsigned length);
void plugin_bytes(const uint8_t* code, unsigned length);
void plugin_fetch(unsigned offset, uint64_t value, unsigned size);
/* Keep callback dispatch out of the inline integer operand helpers. */
__attribute__((cold, noinline)) void plugin_gpr(unsigned reg, bool write, uint64_t value);
void plugin_value(uint64_t address, __uint128_t value, unsigned size, bool write);
void plugin_memory(uint64_t address, const void* bytes, unsigned size, bool write);
void plugin_atomic(uint64_t address, unsigned size, AemuAtomicOp op, bool success);
void plugin_syscall(uint64_t number, const uint64_t args[6]);
void plugin_syscall_ret(uint64_t number, int64_t result);

#define PLUGIN_EVENT(mask, call)                                      \
    do {                                                              \
        if (__builtin_expect(!!(interp_plugin_events & (mask)), 0)) { \
            call;                                                     \
        }                                                             \
    } while (0)
#else
#define PLUGIN_EVENT(mask, call) ((void)0)
#endif

#define interp_plugin_word(...) PLUGIN_EVENT(PLUGIN_CODE | PLUGIN_WORD, plugin_word(__VA_ARGS__))
#define interp_plugin_bytes(...) PLUGIN_EVENT(PLUGIN_CODE, plugin_bytes(__VA_ARGS__))
#define interp_plugin_fetch(...) PLUGIN_EVENT(PLUGIN_CODE, plugin_fetch(__VA_ARGS__))
#define interp_plugin_gpr(...) PLUGIN_EVENT(PLUGIN_GPR, plugin_gpr(__VA_ARGS__))
#define interp_plugin_value(...) PLUGIN_EVENT(PLUGIN_MEMORY, plugin_value(__VA_ARGS__))
#define interp_plugin_memory(...) PLUGIN_EVENT(PLUGIN_MEMORY, plugin_memory(__VA_ARGS__))
#define interp_plugin_atomic(...) PLUGIN_EVENT(PLUGIN_ATOMIC, plugin_atomic(__VA_ARGS__))
#define interp_plugin_syscall(...) PLUGIN_EVENT(PLUGIN_SYSCALL, plugin_syscall(__VA_ARGS__))
#define interp_plugin_syscall_ret(...) PLUGIN_EVENT(PLUGIN_SYSCALL_RET, plugin_syscall_ret(__VA_ARGS__))

#endif
