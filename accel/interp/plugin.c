#include "qemu/osdep.h"
#include "exec/plugin.h"
#include "exec/interp-runtime.h"
#include "exec/interp-control.h"
#include "exec/target.h"
#include "qemu/bswap.h"
#ifndef CONFIG_USER_ONLY
#include "migration/checkpoint.h"
#endif
#include <dlfcn.h>

typedef struct InterpPlugin {
    void* handle;
    AemuPluginInfo info;
    AemuPluginCallbacks ops;
    AemuPluginInsn insn;
    unsigned events;
    bool pending;
} InterpPlugin;

/* Operand helpers often only have an architectural register file. Scope
 * their callbacks to the current instruction, including nonlocal exits. */
static __thread InterpPlugin* active;
__thread unsigned interp_plugin_events;

static bool read_register(void* cpu, unsigned reg, uint64_t* value) {
    return interp_read_reg(cpu, reg, value);
}

static bool read_virtual(void* cpu, uint64_t addr, void* buf, size_t size) {
    return interp_read_virtual(cpu, addr, buf, size);
}

static bool read_ram(void* cpu, uint64_t addr, void* buf, size_t size) {
    return interp_read_ram(cpu, addr, buf, size);
}

static int plugin_save_checkpoint(void* cpu, const char* prefix) {
#ifdef CONFIG_USER_ONLY
    (void)cpu;
    (void)prefix;
    return -ENOTSUP;
#else
    return save_checkpoint(cpu, prefix);
#endif
}

static bool install(InterpPlugin* p, const char* args) {
    __typeof__(&aemu_plugin_install_v4) init = dlsym(p->handle, "aemu_plugin_install_v4");
    return init && init(&p->info, args, &p->ops) == 0;
}

bool interp_plugin_open(CPUState* cpu, const char* spec) {
    InterpPlugin* p = calloc(1, sizeof(*p));
    if (!p) {
        perror("plugin");
        return false;
    }
    const char* comma = strchr(spec, ',');
    const char* args = comma ? comma + 1 : "";
    char* path = strndup(spec, comma ? (size_t)(comma - spec) : strlen(spec));
    if (!path) {
        perror("plugin path");
        free(p);
        return false;
    }
    p->handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    free(path);
    if (!p->handle) {
        fprintf(stderr, "aemu: %s\n", dlerror());
        free(p);
        return false;
    }
    p->info = (AemuPluginInfo){
        .abi = AEMU_PLUGIN_ABI,
        .architecture = interp_target.name,
#ifdef CONFIG_USER_ONLY
        .user_mode = true,
#endif
        .word_bits = interp_target.word_bits,
        .gpr_count = interp_target.gpr_count,
        .cpu = cpu,
        .reg_name = interp_reg_name,
        .read_reg = read_register,
        .read_virtual = read_virtual,
        .read_ram = read_ram,
        .save_checkpoint = plugin_save_checkpoint,
    };
    if (!install(p, args)) {
        fprintf(stderr, "aemu: cannot install plugin %s for %s\n", spec, p->info.architecture);
        dlclose(p->handle);
        free(p);
        return false;
    }
    p->events = (p->ops.end ? PLUGIN_CODE : 0) |
                (p->ops.fetched_word ? PLUGIN_WORD : 0) |
                (p->ops.gpr ? PLUGIN_GPR : 0) |
                (p->ops.memory ? PLUGIN_MEMORY : 0) |
                (p->ops.atomic ? PLUGIN_ATOMIC : 0) |
                (p->ops.syscall ? PLUGIN_SYSCALL : 0) |
                (p->ops.syscall_ret ? PLUGIN_SYSCALL_RET : 0);
    cpu->runtime.plugin = p;
    return true;
}

void interp_plugin_close(CPUState* cpu) {
    InterpPlugin* p = cpu->runtime.plugin;
    if (!p) {
        return;
    }
    if (p->ops.stop) {
        p->ops.stop(p->ops.opaque);
    }
    cpu->runtime.plugin = NULL;
    dlclose(p->handle);
    free(p);
}

bool interp_plugin_begin(CPUState* cpu) {
    InterpPlugin* p = cpu->runtime.plugin;
    uint64_t pc = interp_current_pc(cpu);
    if (p->events & PLUGIN_CODE) {
        p->insn.pc = pc;
        p->insn.length = 0;
        p->pending = true;
    }
    if (p->ops.begin) {
        p->ops.begin(p->ops.opaque, pc);
    }
    /* A begin-only observer never needs an operand or completion scope. */
    if (!p->events) {
        return false;
    }
    active = p;
    interp_plugin_events = p->events;
    return true;
}

void interp_plugin_suspend(void) {
    /* Exception delivery may itself leave through the trap path. Do not
     * count its internal operands or lose the interrupted instruction. */
    active = NULL;
    interp_plugin_events = 0;
}

void interp_plugin_end(CPUState* cpu, bool retired) {
    InterpPlugin* p = cpu->runtime.plugin;
    interp_plugin_suspend();
    if (!p || !p->pending) {
        return;
    }
    p->pending = false;
    p->insn.next_pc = interp_current_pc(cpu);
    p->insn.result = retired ? AEMU_INSN_RETIRED : cpu->runtime.stop == INTERP_STOP_EXIT  ? AEMU_INSN_EXIT
                                               : cpu->runtime.stop == INTERP_STOP_SYSCALL ? AEMU_INSN_SYSCALL
                                                                                          : AEMU_INSN_TRAP;
    if (p->ops.end) {
        p->ops.end(p->ops.opaque, &p->insn);
    }
}

void plugin_word(uint64_t pc, uint32_t word, unsigned length) {
    InterpPlugin* p = active;
    if (p->ops.end) {
        p->insn.length = length;
        stl_le_p(p->insn.bytes, word);
    }
    if (p->ops.fetched_word) {
        p->ops.fetched_word(p->ops.opaque, pc, word, length);
    }
}

void plugin_bytes(const uint8_t* code, unsigned length) {
    assert(length <= sizeof(active->insn.bytes));
    active->insn.length = length;
    memcpy(active->insn.bytes, code, length);
}

void plugin_fetch(unsigned offset, uint64_t value, unsigned size) {
    assert(offset <= sizeof(active->insn.bytes) && size <= sizeof(active->insn.bytes) - offset);
    stn_le_p(active->insn.bytes + offset, size, value);
    active->insn.length = offset + size;
}

void plugin_gpr(unsigned reg, bool write, uint64_t value) {
    unsigned bits = interp_target.word_bits;
    active->ops.gpr(active->ops.opaque, reg, bits / 8, 0, write, bits == 32 ? (uint32_t)value : value);
}

void plugin_atomic(uint64_t address, unsigned size, AemuAtomicOp op, bool success) {
    active->ops.atomic(active->ops.opaque, address, size, op, success);
}

void plugin_syscall(uint64_t number, const uint64_t args[6]) {
    active->ops.syscall(active->ops.opaque, number, args);
}

void plugin_syscall_ret(uint64_t number, int64_t result) {
    active->ops.syscall_ret(active->ops.opaque, number, result);
}

void plugin_value(uint64_t address, __uint128_t value, unsigned size, bool write) {
    uint64_t data[] = {cpu_to_le64(value), cpu_to_le64(value >> 64)};
    assert(size <= sizeof(data));
    plugin_memory(address, data, size, write);
}

void plugin_memory(uint64_t address, const void* bytes, unsigned size, bool write) {
    InterpPlugin* p = active;
    if (p->ops.memory) {
        p->ops.memory(p->ops.opaque, address, bytes, size, write);
    }
}
