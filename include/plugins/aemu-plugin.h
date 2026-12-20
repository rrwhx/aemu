#ifndef AEMU_PLUGIN_H
#define AEMU_PLUGIN_H

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One instance per CPU. Callback arguments are borrowed until return.
 * begin precedes fetch. end may report a partial instruction or zero
 * bytes on a fetch exception. Never retry a fetch for instrumentation. */
enum { AEMU_PLUGIN_ABI = 4,
       AEMU_PLUGIN_MAX_BYTES = 15 };
typedef enum AemuInsnResult {
    AEMU_INSN_RETIRED,
    AEMU_INSN_TRAP,
    AEMU_INSN_EXIT,
    AEMU_INSN_SYSCALL,
} AemuInsnResult;

typedef struct AemuPluginInsn {
    uint64_t pc, next_pc;
    uint8_t bytes[AEMU_PLUGIN_MAX_BYTES];
    uint8_t length;
    AemuInsnResult result;
} AemuPluginInsn;

typedef struct AemuPluginInfo {
    unsigned abi;
    const char* architecture;
    bool user_mode;
    unsigned word_bits, gpr_count;
    void* cpu;
    const char* (*reg_name)(unsigned reg, char name[16]);
    bool (*read_reg)(void* cpu, unsigned reg, uint64_t* value);
    bool (*read_virtual)(void* cpu, uint64_t address, void* buf, size_t size);
    bool (*read_ram)(void* cpu, uint64_t address, void* buf, size_t size);
    /* Return zero on success or a negative errno. System mode only. */
    int (*save_checkpoint)(void* cpu, const char* prefix);
} AemuPluginInfo;

typedef enum AemuAtomicOp {
    AEMU_ATOMIC_RMW,
    AEMU_ATOMIC_CAS,
    AEMU_ATOMIC_LR,
    AEMU_ATOMIC_SC,
} AemuAtomicOp;

typedef struct AemuPluginCallbacks {
    void* opaque;
    void (*begin)(void* opaque, uint64_t pc);
    /* AArch64, LoongArch and RISC-V only. The complete 2- or 4-byte
     * instruction word is available after fetch and before execution. */
    void (*fetched_word)(void* opaque, uint64_t pc, uint32_t word, unsigned length);
    void (*end)(void* opaque, const AemuPluginInsn* insn);
    /* Whole register before a read or after a write. size = word_bits / 8, shift = 0. */
    void (*gpr)(void* opaque, unsigned reg, unsigned size, unsigned shift,
                bool write, uint64_t value);
    /* Successful data accesses, in guest byte order. */
    void (*memory)(void* opaque, uint64_t address, const void* data, unsigned size, bool write);
    void (*stop)(void* opaque);
    /* One outcome per guest atomic operation, independent of host retries.
     * A failed comparison or lost reservation reports success=false. */
    void (*atomic)(void* opaque, uint64_t address, unsigned size, AemuAtomicOp op, bool success);
    /* Linux-user only. A non-returning syscall has no syscall_ret event. */
    void (*syscall)(void* opaque, uint64_t number, const uint64_t args[6]);
    void (*syscall_ret)(void* opaque, uint64_t number, int64_t result);
} AemuPluginCallbacks;

/* Return zero on success. info remains valid through stop. */
int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops);

#ifdef __cplusplus
}
#endif

#endif /* AEMU_PLUGIN_H */
