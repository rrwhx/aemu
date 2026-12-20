/* Exercise 8254 output modes, transitions, timer scheduling and restore. */
#include "qemu/osdep.h"
#include "hw/timer/i8254.h"

#include <assert.h>

static MachineState machine;
static I8254State pit;
static uint64_t now_ticks;
static bool irq_level;
static unsigned rises;

uint64_t machine_clock_read(const MachineState* machine) {
    return now_ticks;
}

static void set_irq(void* opaque, int irq, int level) {
    if (level && !irq_level) {
        rises++;
    }
    irq_level = level;
}

static void write_reg(unsigned offset, unsigned value) {
    assert(i8254_io_ops.access.write(&pit, offset, value, 1) == IO_OK);
}

static uint8_t read_reg(unsigned offset) {
    uint64_t value = 0;
    assert(i8254_io_ops.access.read(&pit, offset, 1, &value) == IO_OK);
    return value;
}

static void reset_pit(void) {
    now_ticks = 0;
    irq_level = false;
    rises = 0;
    i8254_io_ops.reset(&pit);
}

static void program_channel0(unsigned mode, unsigned count, uint64_t now) {
    now_ticks = now;
    write_reg(3, 0x30 | (mode << 1));
    write_reg(0, count & 0xff);
    write_reg(0, (count >> 8) & 0xff);
}

static void test_reset_square_wave(void) {
    reset_pit();
    assert(!irq_level && rises == 0);
    assert(machine_timer_deadline(&machine, 0, false) == 32768);
    machine_update_timers(&machine, 32768);
    assert(!irq_level && rises == 0);
    assert(machine_timer_deadline(&machine, 32768, false) == 65536);
    machine_update_timers(&machine, 65535);
    assert(!irq_level);
    machine_update_timers(&machine, 65536);
    assert(irq_level && rises == 1);
    assert(i8254_output(&pit, 0, 65536));
    assert(machine_timer_deadline(&machine, 65536, false) == 98304);
    assert(machine_timer_deadline(&machine, 65536, true) == 131072);
}

static void test_mode2_rate_generator(void) {
    reset_pit();
    program_channel0(2, 10, 1000);
    assert(!irq_level && !i8254_output(&pit, 0, 1000));
    assert(!i8254_output(&pit, 0, 1009));
    assert(i8254_output(&pit, 0, 1010) && !i8254_output(&pit, 0, 1011));
    assert(machine_timer_deadline(&machine, 1000, false) == 1010);
    machine_update_timers(&machine, 1009);
    assert(!irq_level);
    machine_update_timers(&machine, 1010);
    assert(irq_level && rises == 1);
    assert(machine_timer_deadline(&machine, 1010, false) == 1011);
    machine_update_timers(&machine, 1011);
    assert(!irq_level);
    assert(machine_timer_deadline(&machine, 1011, false) == 1020);
    machine_update_timers(&machine, 1020);
    assert(irq_level && rises == 2);
    assert(machine_timer_deadline(&machine, 1020, true) == 1030);
}

static void test_modes_0_and_4(void) {
    reset_pit();
    program_channel0(0, 5, 2000);
    assert(!irq_level && !i8254_output(&pit, 0, 2004));
    assert(i8254_output(&pit, 0, 2005) && i8254_output(&pit, 0, 3000));
    assert(machine_timer_deadline(&machine, 2000, false) == 2005);
    machine_update_timers(&machine, 2005);
    assert(irq_level && rises == 1);
    assert(machine_timer_deadline(&machine, 2005, false) == UINT64_MAX);

    reset_pit();
    program_channel0(4, 5, 3000);
    assert(!irq_level && !i8254_output(&pit, 0, 3004));
    assert(i8254_output(&pit, 0, 3005) && !i8254_output(&pit, 0, 3006));
    assert(machine_timer_deadline(&machine, 3000, false) == 3005);
    machine_update_timers(&machine, 3005);
    assert(irq_level && rises == 1);
    assert(machine_timer_deadline(&machine, 3005, false) == 3006);
    machine_update_timers(&machine, 3006);
    assert(!irq_level);
    assert(machine_timer_deadline(&machine, 3006, false) == UINT64_MAX);
    machine_update_timers(&machine, 3010);
    assert(!irq_level && rises == 1);
}

static void test_mode3_count(void) {
    reset_pit();
    program_channel0(3, 5, 4000);
    assert(irq_level && rises == 1);
    assert(i8254_output(&pit, 0, 4000));
    assert(!i8254_output(&pit, 0, 4003));
    assert(i8254_output(&pit, 0, 4005));
    assert(machine_timer_deadline(&machine, 4000, false) == 4003);
    machine_update_timers(&machine, 4003);
    assert(!irq_level);
    assert(machine_timer_deadline(&machine, 4003, false) == 4005);
    machine_update_timers(&machine, 4005);
    assert(irq_level && rises == 2);
    assert(machine_timer_deadline(&machine, 4005, false) == 4008);

    reset_pit();
    program_channel0(2, 1, 5000);
    assert(!irq_level && !i8254_output(&pit, 0, 5000));
    assert(i8254_output(&pit, 0, 5001));
    assert(machine_timer_deadline(&machine, 5000, false) == 5001);
    machine_update_timers(&machine, 5001);
    assert(irq_level && rises == 1);
    assert(machine_timer_deadline(&machine, 5001, false) == UINT64_MAX);
    machine_update_timers(&machine, 6000);
    assert(irq_level && rises == 1);
}

static void test_speaker_and_latch(void) {
    reset_pit();
    now_ticks = 6000;
    write_reg(3, 0xb6); /* Channel 2, LSB/MSB, mode 3. */
    write_reg(2, 4);
    write_reg(2, 0);
    assert(i8254_output(&pit, 2, 6000) && !i8254_output(&pit, 2, 6002));
    assert(i8254_output(&pit, 2, 6004));
    now_ticks = 6001;
    i8254_trigger(&pit, 2);
    assert(i8254_output(&pit, 2, 6001) && !i8254_output(&pit, 2, 6003));

    reset_pit();
    now_ticks = 7000;
    write_reg(3, 0x30);
    write_reg(0, 0x34);
    write_reg(0, 0x12);
    write_reg(3, 0x00); /* Latch channel 0. */
    assert(read_reg(0) == 0x34 && read_reg(0) == 0x12);
}

static void round_trip(void) {
    uint8_t image[256];
    FILE* stream = fmemopen(image, sizeof(image), "w+b");
    assert(stream);
    assert(i8254_io_ops.checkpoint(&pit, stream, true) == 0);
    i8254_io_ops.reset(&pit);
    rewind(stream);
    assert(i8254_io_ops.checkpoint(&pit, stream, false) == 0);
    fclose(stream);
    i8254_io_ops.post_load(&pit);
}

static void test_checkpoint(void) {
    reset_pit();
    now_ticks = 1000;
    round_trip();
    assert(!irq_level && !rises);
    assert(machine_timer_deadline(&machine, now_ticks, false) == 32768);
    machine_update_timers(&machine, 65536);
    assert(irq_level && rises == 1);

    reset_pit();
    program_channel0(2, 10, 8000);
    now_ticks = 8005;
    round_trip();
    assert(machine_timer_deadline(&machine, 8005, false) == 8010);
    assert(!irq_level);
    now_ticks = 8010;
    machine_update_timers(&machine, now_ticks);
    assert(irq_level && rises == 1);
    round_trip();
    assert(irq_level && machine_timer_deadline(&machine, now_ticks, false) == 8011);
    machine_update_timers(&machine, 8011);
    assert(!irq_level);
}

int main(void) {
    IRQState output = {.handler = set_irq, .target = "test"};
    i8254_init(&pit, &machine, 1, output, NULL, NULL);
    test_reset_square_wave();
    test_mode2_rate_generator();
    test_modes_0_and_4();
    test_mode3_count();
    test_speaker_and_latch();
    test_checkpoint();
    guest_timer_deinit(&pit.guest_timer);
    return 0;
}
