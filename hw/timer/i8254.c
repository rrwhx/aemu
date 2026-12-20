/* 8254 programmable interval timer. Channel 0 drives the board IRQ. */
#include "qemu/osdep.h"
#include "hw/timer/i8254.h"
#include "migration/stream.h"

#include <assert.h>

uint64_t i8254_ticks(const I8254State* pit) {
    return machine_clock_read(pit->machine) / pit->ticks_per_cycle;
}

static uint32_t pit_count(I8254Channel* ch, uint64_t now) {
    uint64_t elapsed = now > ch->start ? now - ch->start : 0;
    if (ch->mode == 2 || ch->mode == 3) {
        elapsed %= ch->reload;
        if (ch->mode == 3) {
            elapsed = (elapsed * 2) % ch->reload;
        }
    }
    return ch->reload - elapsed;
}

static unsigned pit_read(I8254Channel* ch, uint64_t now) {
    unsigned value = ch->latched ? ch->latch : pit_count(ch, now);
    if (ch->access == 2 || ch->high_read) {
        value >>= 8;
    }
    ch->high_read = ch->access == 3 && !ch->high_read;
    if (!ch->high_read) {
        ch->latched = false;
    }
    return value & 255;
}

/* QEMU's pit_get_out waveform, expressed in absolute PIT ticks. */
static bool pit_get_out(const I8254Channel* ch, uint64_t now) {
    uint64_t d = now > ch->start ? now - ch->start : 0;
    switch (ch->mode) {
    case 0:
    case 1:
        return d >= ch->reload;
    case 2:
        return d != 0 && d % ch->reload == 0;
    case 3:
        return d % ch->reload < ((ch->reload + 1) >> 1);
    case 4:
    case 5:
        return d == ch->reload;
    default:
        return false;
    }
}

static uint64_t pit_tick_after(uint64_t now, uint64_t delta) {
    return delta <= UINT64_MAX - now ? now + delta : UINT64_MAX;
}

/* Return the next output transition after now, or UINT64_MAX. */
static uint64_t pit_next_transition(const I8254Channel* ch, uint64_t now) {
    uint64_t n = ch->reload;
    uint64_t d = now > ch->start ? now - ch->start : 0;
    switch (ch->mode) {
    case 0:
    case 1:
        return d < n ? pit_tick_after(now, n - d) : UINT64_MAX;
    case 2:
        if (n == 1) {
            return d < 1 ? pit_tick_after(now, 1 - d) : UINT64_MAX;
        }
        if (d % n == 0) {
            return pit_tick_after(now, d == 0 ? n : 1);
        }
        return pit_tick_after(now, n - d % n);
    case 3: {
        if (n == 1) {
            return UINT64_MAX;
        }
        uint64_t half = (n + 1) >> 1;
        uint64_t r = d % n;
        return pit_tick_after(now, r < half ? half - r : n - r);
    }
    case 4:
    case 5:
        if (d < n) {
            return pit_tick_after(now, n - d);
        }
        return d == n ? pit_tick_after(now, 1) : UINT64_MAX;
    default:
        return UINT64_MAX;
    }
}

/* Next rising output edge after now; idle waits do not need falling edges. */
static uint64_t pit_next_rising(const I8254Channel* ch, uint64_t now) {
    uint64_t n = ch->reload;
    uint64_t d = now > ch->start ? now - ch->start : 0;
    switch (ch->mode) {
    case 0:
    case 1:
        return d < n ? pit_tick_after(now, n - d) : UINT64_MAX;
    case 2:
        if (n == 1) {
            return d < 1 ? pit_tick_after(now, 1 - d) : UINT64_MAX;
        }
        return pit_tick_after(now, d % n == 0 ? n : n - d % n);
    case 3:
        if (n == 1) {
            return UINT64_MAX;
        }
        return pit_tick_after(now, d % n == 0 ? n : n - d % n);
    case 4:
    case 5:
        return d < n ? pit_tick_after(now, n - d) : UINT64_MAX;
    default:
        return UINT64_MAX;
    }
}

static void pit_arm_expires(I8254State* pit) {
    if (pit->expires != UINT64_MAX &&
        pit->expires <= UINT64_MAX / pit->ticks_per_cycle) {
        guest_timer_mod(&pit->guest_timer, pit->expires * pit->ticks_per_cycle);
    } else {
        pit->expires = UINT64_MAX;
        guest_timer_del(&pit->guest_timer);
    }
}

static void pit_drive_irq(I8254State* pit, bool level) {
    pit->irq_level = level;
    qemu_set_irq(&pit->output, level);
}

static void pit_update_output(I8254State* pit, uint64_t now) {
    I8254Channel* ch = &pit->channels[0];
    pit_drive_irq(pit, pit_get_out(ch, now));
    pit->expires = pit_next_transition(ch, now);
    pit_arm_expires(pit);
}

static void pit_timer_fire(void* opaque, uint64_t now_ticks) {
    I8254State* pit = opaque;
    if (pit->expires == UINT64_MAX) {
        return;
    }
    /* Step from the scheduled transition time, matching QEMU's timer
     * callback. A late wake catches up every missed edge in order. */
    (void)now_ticks;
    pit_update_output(pit, pit->expires);
}

static void pit_load_count(I8254State* pit, unsigned index, unsigned value, uint64_t now) {
    I8254Channel* ch = &pit->channels[index];
    ch->reload = value ? value : 65536;
    ch->start = now;
    if (index == 0) {
        pit_update_output(pit, now);
    }
}

static void pit_write(I8254State* pit, unsigned index, unsigned value, uint64_t now) {
    I8254Channel* ch;
    if (index == 3) {
        unsigned select = value >> 6;
        if (select == 3) {
            return; /* 8254 read-back is optional on an ISA PC */
        }
        ch = &pit->channels[select];
        if (!(value & 0x30)) {
            if (!ch->latched) {
                ch->latch = pit_count(ch, now);
                ch->latched = true;
            }
        } else {
            ch->access = (value >> 4) & 3;
            ch->mode = (value >> 1) & 7;
            if (ch->mode >= 6) {
                ch->mode -= 4;
            }
            ch->latched = ch->high_write = ch->high_read = false;
        }
        return;
    }
    ch = &pit->channels[index];
    if (ch->access == 3 && !ch->high_write) {
        ch->write_latch = value;
        ch->high_write = true;
        return;
    }
    if (ch->access == 2 || ch->high_write) {
        value = (value << 8) | (ch->high_write ? ch->write_latch : 0);
    }
    ch->high_write = false;
    pit_load_count(pit, index, value, now);
}

static IoResult pit_io_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    I8254State* pit = opaque;
    if (offset == 3) {
        return IO_ACCESS_ERROR;
    }
    *value = pit_read(&pit->channels[offset], i8254_ticks(pit));
    return IO_OK;
}

static IoResult pit_io_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    I8254State* pit = opaque;
    pit_write(pit, offset, value, i8254_ticks(pit));
    return IO_OK;
}

static uint64_t pit_idle_deadline(void* opaque, uint64_t now_ticks) {
    I8254State* pit = opaque;
    if ((pit->can_wake && !pit->can_wake(pit->wake_opaque))) {
        return UINT64_MAX;
    }
    uint64_t now = now_ticks / pit->ticks_per_cycle;
    uint64_t rising = pit_next_rising(&pit->channels[0], now);
    if (rising == UINT64_MAX || rising > UINT64_MAX / pit->ticks_per_cycle) {
        return UINT64_MAX;
    }
    return rising * pit->ticks_per_cycle;
}

static void pit_reset(void* opaque) {
    I8254State* pit = opaque;
    uint64_t now = i8254_ticks(pit);
    for (unsigned i = 0; i < ARRAY_SIZE(pit->channels); i++) {
        pit->channels[i] = (I8254Channel){.access = 3, .mode = 3, .reload = 65536, .start = now};
    }
    pit_drive_irq(pit, false);
    pit->expires = pit_next_transition(&pit->channels[0], now);
    pit_arm_expires(pit);
}

static void pit_post_load(void* opaque) {
    I8254State* pit = opaque;
    /* Reset holds IRQ0 low during the first high half of mode 3. Recomputing
     * the waveform here would latch a new edge in the restored 8259. */
    pit_drive_irq(pit, pit->irq_level);
    pit_arm_expires(pit);
}

void i8254_init(I8254State* pit, MachineState* machine, unsigned ticks_per_cycle,
                IRQState output, bool (*can_wake)(void*), void* wake_opaque) {
    *pit = (I8254State){
        .machine = machine,
        .expires = UINT64_MAX,
        .ticks_per_cycle = ticks_per_cycle,
        .output = output,
        .can_wake = can_wake,
        .wake_opaque = wake_opaque,
    };
    assert(guest_timer_init(&pit->guest_timer, machine, "i8254", pit_timer_fire, pit));
    pit->guest_timer.idle_deadline = pit_idle_deadline;
}

bool i8254_output(const I8254State* pit, unsigned channel, uint64_t now) {
    return pit_get_out(&pit->channels[channel], now);
}

void i8254_trigger(I8254State* pit, unsigned channel) {
    I8254Channel* ch = &pit->channels[channel];
    uint64_t now = i8254_ticks(pit);
    switch (ch->mode) {
    case 1:
    case 2:
    case 3:
    case 5:
        ch->start = now;
        if (channel == 0) {
            pit_update_output(pit, now);
        }
        break;
    default:
        break;
    }
}

static int pit_checkpoint(void* opaque, FILE* stream, bool save) {
    I8254State* device = opaque;
    for (size_t i = 0; i < ARRAY_SIZE(device->channels); i++) {
        I8254Channel* pit = &device->channels[i];
        CKPT_FIELD(pit->reload);
        CKPT_FIELD(pit->start);
        CKPT_FIELD(pit->latch);
        CKPT_FIELD(pit->write_latch);
        CKPT_FIELD(pit->access);
        CKPT_FIELD(pit->mode);
        CKPT_FIELD(pit->high_read);
        CKPT_FIELD(pit->high_write);
        CKPT_FIELD(pit->latched);
        if (!pit->reload || pit->reload > 65536) {
            return -EINVAL;
        }
    }
    CKPT_FIELD(device->expires);
    CKPT_FIELD(device->irq_level);
    return 0;
}

const DeviceClass i8254_io_ops = {
    .access = {
        .read = pit_io_read,
        .write = pit_io_write,
        .widths = IO_WIDTH_1,
    },
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = pit_reset,
    .checkpoint_id = "i8254",
    .checkpoint = pit_checkpoint,
    .post_load = pit_post_load,
};
