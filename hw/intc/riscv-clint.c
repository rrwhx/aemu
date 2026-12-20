#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "hw/intc/riscv-clint.h"
#include "migration/checkpoint.h"

#include <assert.h>

enum {
    CLINT_MSIP = 0x0000,
    CLINT_MTIMECMP = 0x4000,
    CLINT_MTIME = 0xbff8,
};

typedef struct RiscvClint {
    MachineState* machine;
    CPUState* hart;
    IRQState software, timer;
    uint64_t mtimecmp, time_offset;
    bool msip;
    GuestTimer guest_timer;
} RiscvClint;

static uint64_t clint_time(void* opaque, uint64_t now) {
    const RiscvClint* clint = opaque;
    return now + clint->time_offset;
}

static void clint_update(void* opaque, uint64_t now) {
    RiscvClint* clint = opaque;
    bool level = guest_timer_sample(clint_time(clint, now), clint->mtimecmp, true).asserted;
    if (level != ((cpu_env(clint->hart)->mip & MIP_MTIP) != 0)) {
        qemu_set_irq(&clint->timer, level);
    }
}

static uint64_t clint_deadline(const RiscvClint* clint, uint64_t now, bool idle) {
    if (idle && !(cpu_env(clint->hart)->mie & MIP_MTIP)) {
        return UINT64_MAX;
    }
    uint64_t mtime = now + clint->time_offset;
    return guest_timer_compare_deadline(now, mtime, clint->mtimecmp, idle);
}

static void clint_arm(RiscvClint* clint, uint64_t now) {
    guest_timer_mod(&clint->guest_timer, clint_deadline(clint, now, false));
}

static void clint_fire(void* opaque, uint64_t now) {
    RiscvClint* clint = opaque;
    clint_update(clint, now);
    clint_arm(clint, now);
}

static uint64_t clint_idle_deadline(void* opaque, uint64_t now) {
    return clint_deadline(opaque, now, true);
}

static bool clint_accepts(void* opaque, uint64_t offset, unsigned size, bool write, uint64_t value) {
    switch (offset) {
    case CLINT_MSIP:
    case CLINT_MTIMECMP + 4:
    case CLINT_MTIME + 4:
        return size == 4;
    case CLINT_MTIMECMP:
    case CLINT_MTIME:
        return true;
    default:
        return false;
    }
}

static IoResult clint_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    RiscvClint* clint = opaque;
    if (offset == CLINT_MSIP) {
        *value = clint->msip;
        return IO_OK;
    }
    uint64_t reg = offset < CLINT_MTIME ? clint->mtimecmp : clint_time(clint, machine_clock_read(clint->machine));
    if (size == 4) {
        reg = (uint32_t)(reg >> ((offset & 4) * 8));
    }
    *value = reg;
    return IO_OK;
}

static uint64_t clint_write_register(uint64_t old, uint64_t offset, unsigned size, uint64_t value) {
    if (size == 8) {
        return value;
    }
    unsigned shift = (offset & 4) * 8;
    uint64_t mask = (uint64_t)UINT32_MAX << shift;
    return (old & ~mask) | ((uint64_t)(uint32_t)value << shift);
}

static IoResult clint_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    RiscvClint* clint = opaque;
    if (offset == CLINT_MSIP) {
        clint->msip = value & 1;
        qemu_set_irq(&clint->software, clint->msip);
        return IO_OK;
    }

    uint64_t now = machine_clock_read(clint->machine);
    uint64_t mtime = clint_time(opaque, now);
    if (offset < CLINT_MTIME) {
        clint->mtimecmp = clint_write_register(clint->mtimecmp, offset, size, value);
    } else {
        mtime = clint_write_register(mtime, offset, size, value);
        clint->time_offset = mtime - now;
    }
    clint_update(clint, now);
    clint_arm(clint, now);
    if (offset >= CLINT_MTIME) {
        /* MTIME changes the counter seen by the S/VS architectural timer. */
        interp_cpu_timer_rearm(clint->hart);
    }
    return IO_OK;
}

static int clint_checkpoint(void* opaque, FILE* stream, bool save) {
    RiscvClint* clint = opaque;
    CKPT_FIELD(clint->mtimecmp);
    CKPT_FIELD(clint->time_offset);
    CKPT_FIELD(clint->msip);
    return 0;
}

static void clint_post_load(void* opaque) {
    RiscvClint* clint = opaque;
    qemu_set_irq(&clint->software, clint->msip);
    qemu_set_irq(&clint->timer, (cpu_env(clint->hart)->mip & MIP_MTIP) != 0);
    clint_arm(clint, machine_clock_read(clint->machine));
}

static void clint_reset(void* opaque) {
    RiscvClint* clint = opaque;
    guest_timer_del(&clint->guest_timer);
    clint->mtimecmp = UINT64_MAX;
    clint->time_offset = 0;
    clint->msip = false;
}

static void clint_destroy(void* opaque) {
    RiscvClint* clint = opaque;
    guest_timer_deinit(&clint->guest_timer);
    free(clint);
}

static void clint_quiesce(void* opaque) {
    RiscvClint* clint = opaque;
    qemu_irq_lower(&clint->software);
    qemu_irq_lower(&clint->timer);
}

static const DeviceClass clint_io_ops = {
    .access = {
        .read = clint_read,
        .write = clint_write,
        .widths = IO_WIDTH_4 | IO_WIDTH_8,
        .accepts = clint_accepts,
    },
    .fini = clint_destroy,
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset_enter = clint_quiesce,
    .reset = clint_reset,
    .checkpoint_id = "riscv-clint",
    .checkpoint = clint_checkpoint,
    .post_load = clint_post_load,
};

bool riscv_clint_init(MachineState* machine, IoResource resource) {
    RiscvClint* clint = calloc(1, sizeof(*clint));
    if (!clint) {
        return false;
    }
    clint->hart = machine->cpu;
    clint->machine = machine;
    if (!io_register_device(&machine->io, IO_MMIO, resource, clint, &clint_io_ops)) {
        return false;
    }
    IRQState irq = {.handler = riscv_cpu_set_irq, .opaque = machine->cpu, .target = "cpu.irq"};
    irq.n = IRQ_M_SOFT;
    clint->software = machine_connect_irq(machine, "clint.msip", irq);
    irq.n = IRQ_M_TIMER;
    clint->timer = machine_connect_irq(machine, "clint.mtimecmp", irq);
    riscv_cpu_set_rdtime_fn(cpu_env(machine->cpu), clint_time, clint);
    assert(guest_timer_init(&clint->guest_timer, machine, "clint.mtimecmp",
                            clint_fire, clint));
    clint->guest_timer.idle_deadline = clint_idle_deadline;
    interp_cpu_timer_rearm(machine->cpu);
    return true;
}
