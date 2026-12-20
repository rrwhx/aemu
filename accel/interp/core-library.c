#include "qemu/osdep.h"
#include "aemu/core.h"
#include "exec/code-page.h"
#include "exec/interp-control.h"
#include "exec/interp-runtime.h"
#include "hw/core/machine.h"
#include "exec/target.h"
#include <sys/mman.h>

struct AemuCore {
    MachineState machine;
    char* model;
};

const char* aemu_core_architecture(void) {
    return interp_target.name;
}

AemuCoreMode aemu_core_mode(void) {
#ifdef CONFIG_USER_ONLY
    return AEMU_CORE_USER;
#else
    return AEMU_CORE_SYSTEM;
#endif
}

void aemu_core_destroy(AemuCore* core) {
    if (core) {
        machine_destroy(&core->machine);
        free(core->model);
        free(core);
    }
}

AemuCore* aemu_core_create_with_cpu(size_t ram_size, const char* model,
                                    char* message, size_t size) {
    InterpCPUError error = {message, size};
    if (message && size) {
        message[0] = 0;
    }
    if (!ram_size || ram_size > SIZE_MAX - EXEC_PAGE_OFFSET_MASK) {
        interp_cpu_error(&error, "invalid RAM size");
        return NULL;
    }
    ram_size = (ram_size + EXEC_PAGE_OFFSET_MASK) & ~EXEC_PAGE_OFFSET_MASK;
    AemuCore* core = calloc(1, sizeof(*core));
    if (!core || (model && !(core->model = strdup(model)))) {
        free(core);
        interp_cpu_error(&error, "cannot allocate core");
        return NULL;
    }
#ifdef CONFIG_USER_ONLY
    core->machine.mode = MACHINE_MODE_CORE;
#else
    machine_init(&core->machine, MACHINE_MODE_CORE);
#endif
    if (!machine_map_ram(&core->machine, 0, ram_size)) {
        interp_cpu_error(&error, "cannot allocate RAM");
        aemu_core_destroy(core);
        return NULL;
    }
    if (!interp_cpu_reset_core(&core->machine, core->model, &error)) {
        aemu_core_destroy(core);
        return NULL;
    }
    return core;
}

AemuCore* aemu_core_create(size_t ram_size) {
    return aemu_core_create_with_cpu(ram_size, NULL, NULL, 0);
}

bool aemu_core_reset(AemuCore* core) {
    return core && interp_cpu_reset_core(&core->machine, core->model, NULL);
}

static CPUState* core_cpu(AemuCore* core) {
    return core->machine.cpu;
}

bool aemu_core_read_ram(AemuCore* core, uint64_t address, void* buffer, size_t size) {
    return core && interp_read_ram(core_cpu(core), address, buffer, size);
}

bool aemu_core_write_ram(AemuCore* core, uint64_t address, const void* buffer, size_t size) {
    if (!core || !interp_write_ram(core_cpu(core), address, buffer, size)) {
        return false;
    }
    if (size) {
        interp_invalidate_memory(core_cpu(core));
    }
    return true;
}

bool aemu_core_read_reg(AemuCore* core, unsigned reg, uint64_t* value) {
    return core && interp_read_reg(core_cpu(core), reg, value);
}

bool aemu_core_write_reg(AemuCore* core, unsigned reg, uint64_t value) {
    return core && interp_write_reg(core_cpu(core), reg, value);
}

bool aemu_core_reg_info(AemuCore* core, AemuRegGroup group, unsigned index, AemuRegInfo* info) {
    return core && interp_reg_info(core_cpu(core), group, index, info);
}

bool aemu_core_read_register(AemuCore* core, const char* name, void* data, size_t size) {
    return core && interp_read_register(core_cpu(core), name, data, size);
}

bool aemu_core_write_register(AemuCore* core, const char* name, const void* data, size_t size) {
    return core && interp_write_register(core_cpu(core), name, data, size);
}

static AemuCoreStop core_stop(InterpStopReason reason) {
    switch (reason) {
    case INTERP_STOP_BUDGET:
        return AEMU_CORE_BUDGET;
    case INTERP_STOP_HALTED:
        return AEMU_CORE_HALTED;
    case INTERP_STOP_EXCEPTION:
        return AEMU_CORE_EXCEPTION;
    case INTERP_STOP_EXIT:
        return AEMU_CORE_EXIT;
    case INTERP_STOP_SYSCALL:
        return AEMU_CORE_SYSCALL;
    default:
        return AEMU_CORE_FAULT;
    }
}

AemuCoreResult aemu_core_run(AemuCore* core, uint64_t budget) {
    if (!core) {
        return (AemuCoreResult){.stop = AEMU_CORE_FAULT};
    }
    InterpRunResult result = interp_run(core_cpu(core), budget, NULL, NULL);
    return (AemuCoreResult){
        .instructions = result.instructions,
        .pc = result.pc,
        .stop = core_stop(result.stop),
    };
}

bool aemu_core_get_syscall(AemuCore* core, AemuCoreSyscall* call) {
#ifdef CONFIG_USER_ONLY
    if (core && call && core_cpu(core)->runtime.stop == INTERP_STOP_SYSCALL) {
        const LinuxSyscallFrame* syscall = &core_cpu(core)->runtime.user.syscall;
        *call = (AemuCoreSyscall){
            .abi = syscall->abi == LINUX_SYSCALL_I386 ? AEMU_CORE_SYSCALL_I386
                                                      : AEMU_CORE_SYSCALL_NATIVE,
            .number = syscall->number,
            .resume_pc = syscall->resume_pc,
        };
        memcpy(call->args, syscall->args, sizeof(call->args));
        return true;
    }
#endif
    return false;
}

bool aemu_core_get_exception(AemuCore* core, AemuCoreException* exception) {
    if (!core || !exception) {
        return false;
    }
    const AemuCoreException* record = &core_cpu(core)->runtime.exception;
    if (record->source == AEMU_CORE_EXCEPTION_NONE) {
        return false;
    }
    *exception = *record;
    return true;
}
