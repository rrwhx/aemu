/* Interleave two machines and restore two 16550s into a reordered bus. */
#include "qemu/osdep.h"
#include "exec/interp-control.h"
#include "exec/interp-runtime.h"
#include "hw/char/serial.h"
#include "hw/rtc/mc146818.h"
#include "migration/checkpoint.h"

#include <assert.h>
#include <errno.h>
#include <time.h>

_Noreturn void emu_option_error(const char* fmt, ...) {
    abort();
}

enum { TEST_BYTE = 0x100,
       UART0 = 0x10000000,
       UART1 = UART0 + 0x1000 };
enum { UART_DATA,
       UART_IER,
       UART_FCR,
       UART_LCR,
       UART_MCR,
       UART_LSR,
       UART_MSR };
enum { UART_RX_IRQ = 1,
       UART_FIFO_ENABLE = 1,
       UART_FIFO_ITL4 = 0x41, /* FIFO enabled, 4-byte trigger. */
       UART_LOOPBACK = 0x10,
       UART_LCR_DLAB = 0x80 };


typedef struct UartProbe {
    unsigned irq;
    bool pending;
    unsigned count;
    uint8_t last_byte;
} UartProbe;

typedef struct TimerProbe {
    uint64_t expires;
    unsigned count;
    GuestTimer guest;
} TimerProbe;

static void set_uart_irq(void* opaque, int irq, int level) {
    UartProbe* uart = opaque;
    assert(irq == uart->irq);
    uart->pending = level;
}

static void transmit(void* opaque, uint8_t byte) {
    UartProbe* uart = opaque;
    uart->last_byte = byte;
    uart->count++;
}

static void update_timer(void* opaque, uint64_t now) {
    TimerProbe* timer = opaque;
    (void)now;
    timer->count++;
    timer->expires = UINT64_MAX;
}

static DeviceState* register_uart(MachineState* machine, uint64_t base, UartProbe* probe, uint32_t clock_hz) {
    IoResource resource = {.base = base, .size = 8, .irq = probe->irq, .clock_hz = clock_hz};
    IRQState input = {
        .handler = set_uart_irq,
        .opaque = probe,
        .target = "test",
    };
    CharBackend backend = {.write_byte = transmit, .opaque = probe};
    DeviceState* dev = serial_register(&machine->io, IO_MMIO, resource, backend);
    assert(dev);
    /* An unwired UART can be reset before the board connects its output. */
    dev->ops->reset(dev->opaque);
    machine_connect_device_irq(machine, dev, input);
    assert(dev->irq_out->n == probe->irq);
    return dev;
}

static void write_uart(MachineState* machine, uint64_t base, unsigned reg, uint8_t value) {
    assert(io_write(&machine->io, IO_MMIO, base + reg, value, 1) == IO_OK);
}

static uint8_t read_uart(MachineState* machine, uint64_t base, unsigned reg) {
    uint64_t value;
    assert(io_read(&machine->io, IO_MMIO, base + reg, 1, &value) == IO_OK);
    return value;
}

static void queue_bytes(MachineState* machine, uint64_t base, const char* bytes) {
    write_uart(machine, base, UART_FCR, UART_FIFO_ENABLE);
    write_uart(machine, base, UART_IER, UART_RX_IRQ);
    write_uart(machine, base, UART_MCR, UART_LOOPBACK);
    while (*bytes) {
        write_uart(machine, base, UART_DATA, *bytes++);
    }
    write_uart(machine, base, UART_MCR, 0);
}

static void create_machine(MachineState* machine, TimerProbe* timer) {
    machine->clock = (GuestClock){1000000000, 1};
    machine->icount.enabled = true;
    machine_io_bus(machine);
    CPUState* cpu = interp_cpu_create(machine);
    assert(cpu && interp_cpu_configure(cpu, NULL));
    machine->events.console_deadline = UINT64_MAX;
    assert(machine_map_ram(machine, 0, 4096));
    assert(guest_timer_init(&timer->guest, machine, "probe", update_timer, timer));
    if (timer->expires != UINT64_MAX) {
        guest_timer_mod(&timer->guest, timer->expires);
    }
    /* Setup arms timers before execution; keep the initial event poll. */
    machine->cpu->runtime.next_event_icount = machine->cpu->runtime.icount;
}

int checkpoint_cpu_config(CPUState* cpu, FILE* stream, bool save, bool check_cpu) {
    return 0;
}

int checkpoint_cpu_state(CPUState* cpu, FILE* stream, bool save) {
    return checkpoint_u64(stream, save, &cpu_env(cpu)->pc);
}

bool interp_cpu_can_wake(CPUState* cpu) {
    abort();
}

void interp_cpu_deliver_exception(CPUState* cpu) {
    abort();
}

bool interp_cpu_deliver_irq(CPUState* cpu) {
    abort();
}

/* A test instruction sends one byte from this machine's RAM to its UART. */
uint64_t interp_step(CPUState* cpu) {
    MachineState* machine = interp_cpu_machine(cpu);
    if (io_can_write(&machine->io, IO_MMIO, UART0, 0, 1)) {
        uint8_t byte = *machine_ram_ptr(machine, TEST_BYTE, 1);
        write_uart(machine, UART0, UART_DATA, byte);
    }
    return cpu_env(cpu)->pc + 1;
}

typedef struct WindowProbe {
    uint64_t value;
    unsigned transfers, restored;
} WindowProbe;

static int window_checkpoint(void* opaque, FILE* stream, bool save) {
    WindowProbe* probe = opaque;
    probe->transfers++;
    return checkpoint_u64(stream, save, &probe->value);
}

static void window_post_load(void* opaque) {
    WindowProbe* probe = opaque;
    probe->restored++;
}

static void register_windows(IoBus* bus, WindowProbe* probe, bool reverse) {
    static const DeviceClass ops = {
        .access = {.widths = IO_WIDTH_1},
        .checkpoint_policy = IO_CHECKPOINT_SAVED,
        .checkpoint_id = "windows",
        .checkpoint = window_checkpoint,
        .post_load = window_post_load,
    };
    IoRegionConfig windows[] = {
        {.space = IO_PORT, .resource = {.base = 1, .size = 1}, .ops = &ops.access},
        {.space = IO_PORT, .resource = {.base = 2, .size = 1}, .ops = &ops.access},
    };
    unsigned before = io_region_count(bus);
    assert(!io_register_device_regions(bus, probe, &ops, windows, 2) && errno == EINVAL);
    windows[0].primary = windows[1].primary = true;
    assert(!io_register_device_regions(bus, probe, &ops, windows, 2) && errno == EINVAL);
    assert(io_region_count(bus) == before);
    windows[1].primary = false;
    if (reverse) {
        IoRegionConfig first = windows[0];
        windows[0] = windows[1];
        windows[1] = first;
    }
    assert(io_register_device_regions(bus, probe, &ops, windows, 2));
}

static void count_polls(void* opaque, const IoPoll* poll) {
    (*(unsigned*)opaque)++;
}

static void check_device_poll(void) {
    MachineState machine = {0};
    TimerProbe timer = {.expires = 3};
    unsigned polls = 0;
    static const DeviceClass device = {
        .access = {.widths = IO_WIDTH_1},
        .poll_dispatch = count_polls,
        .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    };
    create_machine(&machine, &timer);
    assert(io_register_device(&machine.io, IO_PORT, (IoResource){.base = 1, .size = 1},
                              &polls, &device));
    machine.events.device_deadline = 3;
    assert(interp_run_until(machine.cpu, 3, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(!polls && !timer.count);
    assert(interp_run_until(machine.cpu, 1, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(polls == 1 && timer.count == 1 && machine.events.console_deadline == UINT64_MAX);
    assert(machine.events.device_deadline == 3 + DEVICE_POLL_INSTRUCTIONS);
    machine_destroy(&machine);
}

static void check_icount_clock(const char* prefix) {
    const uint32_t rates[] = {1000000, 10000000, 38181824, 100000000};
    for (unsigned i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        for (unsigned shift = 0; shift <= ICOUNT_MAX_SHIFT; shift++) {
            for (uint64_t ticks = 1; ticks < 200; ticks++) {
                uint64_t deadline = guest_ns_from_ticks(ticks, rates[i]);
                uint64_t n = guest_icount_deadline(deadline, shift, 7);
                assert(guest_ticks_from_ns(guest_icount_ns(n, shift, 7), rates[i]) >= ticks);
                assert(n && guest_ticks_from_ns(guest_icount_ns(n - 1, shift, 7), rates[i]) < ticks);
            }
        }
    }
    assert(guest_icount_ns(UINT64_MAX, 10, 17) == UINT64_MAX);
    assert(guest_icount_deadline(UINT64_MAX, 9, 7) == UINT64_MAX);
    assert(guest_ns_from_ticks(UINT64_MAX - 1, 1000000) == UINT64_MAX);

    MachineState m = {0};
    TimerProbe timer = {.expires = UINT64_MAX};
    create_machine(&m, &timer);
    m.clock.frequency = 10000000;
    m.icount.shift = 3;
    m.virtual_clock.elapsed_ns = 17;
    m.cpu->runtime.icount = 7;
    assert(machine_clock_ns(&m) == 73 && !machine_clock_read(&m));
    assert(save_checkpoint(m.cpu, prefix) == 0);
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s_icount_7", prefix);
    m.icount.shift = 1;
    m.icount.sleep = true;
    timer.expires = 1;
    guest_timer_mod(&timer.guest, timer.expires);
    assert(restore_checkpoint(m.cpu, path, true) == 0);
    assert(machine_clock_ns(&m) == 73 && m.cpu->runtime.icount == 7);
    assert(interp_run_until(m.cpu, 14, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(!timer.count && machine_clock_ns(&m) == 101 && machine_clock_read(&m) == 1);
    assert(interp_run_until(m.cpu, 1, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(timer.count == 1 && machine_clock_ns(&m) == 103);
    machine_destroy(&m);
}

static void configure_uart(MachineState* machine, uint64_t base, uint16_t divider) {
    write_uart(machine, base, UART_FCR, UART_FIFO_ITL4);
    write_uart(machine, base, UART_IER, UART_RX_IRQ);
    write_uart(machine, base, UART_LCR, UART_LCR_DLAB);
    write_uart(machine, base, UART_DATA, divider & 0xff);
    write_uart(machine, base, UART_IER, divider >> 8);
    write_uart(machine, base, UART_LCR, 3);
}

static void check_serial_timers(void) {
    MachineState machine = {0};
    TimerProbe timer = {.expires = UINT64_MAX};
    UartProbe uart[2] = {{.irq = 4}, {.irq = 3}};
    create_machine(&machine, &timer);
    DeviceState* dev0 = register_uart(&machine, UART0, &uart[0], 10000000);
    DeviceState* dev1 = register_uart(&machine, UART1, &uart[1], 100000000);
    io_bus_reset(&machine.io);

    /* A reset 16550 keeps its modem status lines without a host backend. */
    assert(read_uart(&machine, UART0, UART_MSR) == 0xb0);
    assert(read_uart(&machine, UART0, UART_MSR) == 0xb0);

    /* Linux rounds uartclk / (16 * 115200) to 5 on RISC-V and 54 on LoongArch. */
    configure_uart(&machine, UART0, 5);
    configure_uart(&machine, UART1, 54);
    uint8_t a = 'A', b = 'B';
    dev0->ops->console_rx(dev0->opaque, &a, 1);
    dev1->ops->console_rx(dev1->opaque, &b, 1);
    /* One byte is below the 4-byte FIFO trigger; no IRQ before timeout. */
    assert(!uart[0].pending && !uart[1].pending);

    uint64_t first = machine_timer_deadline(&machine, machine_clock_read(&machine), false);
    assert(first == 320000); /* Four 8N1 characters at 125000 baud. */
    machine.virtual_clock.elapsed_ns = first;
    uint64_t now = machine_clock_read(&machine);
    assert(now == first);
    machine_update_timers(&machine, now);
    assert(uart[0].pending && !uart[1].pending);
    uint64_t second = machine_timer_deadline(&machine, now, false);
    assert(second == 345600);
    machine.virtual_clock.elapsed_ns = second;
    now = machine_clock_read(&machine);
    assert(now == second);
    machine_update_timers(&machine, now);
    assert(uart[1].pending);
    assert(read_uart(&machine, UART0, UART_DATA) == 'A' && !uart[0].pending);
    assert(uart[1].pending && read_uart(&machine, UART1, UART_DATA) == 'B' && !uart[1].pending);

    /* Two bytes stay below the trigger level until the FIFO timeout fires. */
    uint8_t pair[2] = {'C', 'D'};
    dev0->ops->console_rx(dev0->opaque, pair, 2);
    assert(!uart[0].pending);
    uint64_t deadline = machine_timer_deadline(&machine, now, false);
    assert(deadline != UINT64_MAX);
    machine.virtual_clock.elapsed_ns = deadline;
    now = machine_clock_read(&machine);
    machine_update_timers(&machine, now);
    assert(uart[0].pending);
    assert(read_uart(&machine, UART0, UART_DATA) == 'C' && !uart[0].pending);
    assert(machine_timer_deadline(&machine, now, false) > now);
    assert(read_uart(&machine, UART0, UART_DATA) == 'D' && !uart[0].pending);
    assert(machine_timer_deadline(&machine, now, false) == UINT64_MAX);

    io_bus_reset(&machine.io);
    assert(read_uart(&machine, UART0, UART_MSR) == 0xb0);
    machine_destroy(&machine);
}

static uint8_t read_cmos(IoBus* bus, unsigned index) {
    io_port_write(bus, 0x70, index, 1);
    return io_port_read(bus, 0x71, 1);
}

static void check_rtc(const char* prefix, bool deterministic) {
    MachineState machine = {0};
    TimerProbe timer = {.expires = UINT64_MAX};
    MC146818State rtc = {.machine = &machine};
    const IoResource ports = {.base = 0x70, .size = 2};
    const uint64_t second = 1000000000;
    create_machine(&machine, &timer);
    machine.icount.enabled = deterministic;
    assert(io_register_device(&machine.io, IO_PORT, ports, &rtc, &mc146818_io_ops));

    time_t before = time(NULL);
    assert(machine_rtc_init(&machine, (RtcBase){0}));
    uint64_t start = machine_rtc_read_ns(&machine);
    if (deterministic) {
        assert(start == UINT64_C(1735689600) * second);
        assert(read_cmos(&machine.io, 6) == 4); /* Wednesday, January 1, 2025 */
        assert(read_cmos(&machine.io, 7) == 1 && read_cmos(&machine.io, 8) == 1);
        assert(read_cmos(&machine.io, 9) == 0x25);
        machine.virtual_clock.elapsed_ns = second - 1;
        assert(read_cmos(&machine.io, 0) == 0);
        machine.cpu->runtime.icount++;
        assert(read_cmos(&machine.io, 0) == 1);
    } else {
        assert((time_t)(start / second) >= before && (time_t)(start / second) <= time(NULL));
        /* Inject elapsed time while the virtual clock is paused. */
        machine.virtual_clock.elapsed_ns = second;
        assert(machine_rtc_read_ns(&machine) == start + second);
    }

    machine.rtc_epoch_ns = UINT64_C(1835395198) * second; /* 2028-02-28 23:59:58 UTC */
    IoBus* bus = &machine.io;
    assert(read_cmos(bus, 0x0a) == 0x26 && read_cmos(bus, 0x0b) == 2);
    assert(read_cmos(bus, 0x0c) == 0 && read_cmos(bus, 0x0d) == 0x80);
    assert(read_cmos(bus, 4) == 0x23 && read_cmos(bus, 2) == 0x59);
    assert(read_cmos(bus, 0x80) == 0x59 && io_port_read(bus, 0x70, 1) == 0);
    io_port_write(bus, 0x71, 0, 1);
    assert(io_port_read(bus, 0x71, 1) == 0x59);
    assert(read_cmos(bus, 7) == 0x28);
    uint64_t saved = machine_rtc_read_ns(&machine);
    assert(save_checkpoint(machine.cpu, prefix) == 0);
    char directory[PATH_MAX];
    int n = snprintf(directory, sizeof(directory), "%s_icount_%" PRIu64, prefix,
                     machine.cpu->runtime.icount);
    assert(n > 0 && n < sizeof(directory));
    machine.rtc_epoch_ns = 0;
    machine.virtual_clock = (VirtualClock){0};
    machine.cpu->runtime.icount = 0;
    io_port_write(bus, 0x70, 0, 1);
    assert(restore_checkpoint(machine.cpu, directory, true) == 0);
    assert(machine_rtc_read_ns(&machine) == saved);
    assert(io_port_read(bus, 0x71, 1) == 0x28);
    machine.virtual_clock.elapsed_ns += second;
    assert(machine_rtc_read_ns(&machine) == saved + second);
    assert(read_cmos(bus, 7) == 0x29 && read_cmos(bus, 8) == 2);
    assert(!read_cmos(bus, 0) && !read_cmos(bus, 2) && !read_cmos(bus, 4));

    machine.rtc_epoch_ns = UINT64_C(4102444797) * second;
    assert(read_cmos(bus, 9) == 0x99 && read_cmos(bus, 0x32) == 0x20);
    machine.rtc_epoch_ns += second;
    assert(read_cmos(bus, 9) == 0 && read_cmos(bus, 0x32) == 0x21);
    machine_destroy(&machine);
}

static void count_release(void* opaque) {
    (*(unsigned*)opaque)++;
    errno = EIO; /* Cleanup must not hide a registration error. */
}

static void check_address_spaces(void) {
    IoBus bus = {0};
    unsigned releases = 0;
    static const DeviceClass ops = {
        .access = {.widths = IO_WIDTH_1},
        .checkpoint_policy = IO_CHECKPOINT_STATELESS,
        .fini = count_release,
    };
    IoResource resource = {.base = 1, .size = 1};
    const DeviceRegistration devices[] = {
        {IO_PORT, resource, &releases, &ops},
        {IO_MMIO, resource, &releases, &ops},
        {IO_PORT, resource, &releases, &ops},
    };
    assert(!io_register_devices(&bus, devices, 3) && errno == EEXIST);
    assert(!bus.device_count && !io_region_count(&bus) && !releases);
    assert(io_register_devices(&bus, devices, 2));
    assert(bus.device_count == 2 && io_region_count(&bus) == 2);
    assert(bus.maps[IO_PORT].regions[0].device == &bus.devices[0]);
    assert(bus.maps[IO_MMIO].regions[0].device == &bus.devices[1]);
    assert(!io_register_device(&bus, IO_SPACE_COUNT, resource, &releases, &ops) && errno == EINVAL);
    assert(bus.device_count == 2 && io_region_count(&bus) == 2 && releases == 1);
    io_bus_destroy(&bus);
    assert(!bus.device_count && !io_region_count(&bus) && releases == 3);
}

static void check_checkpoint_policy(void) {
    IoBus bus = {0};
    IoResource resource = {.base = 1, .size = 1};
    DeviceClass ops = {.access = {.widths = IO_WIDTH_1}};
    assert(!io_register_device(&bus, IO_PORT, resource, NULL, &ops) && errno == EINVAL);
    ops.checkpoint_policy = IO_CHECKPOINT_SAVED;
    assert(!io_register_device(&bus, IO_PORT, resource, NULL, &ops) && errno == EINVAL);
    ops.checkpoint_policy = IO_CHECKPOINT_STATELESS;
    ops.post_load = window_post_load;
    assert(!io_register_device(&bus, IO_PORT, resource, NULL, &ops) && errno == EINVAL);
    ops.post_load = NULL;
    assert(io_register_device(&bus, IO_PORT, resource, NULL, &ops));
}

int main(int argc, char** argv) {
    assert(argc == 2);
    check_checkpoint_policy();
    check_address_spaces();
    check_device_poll();
    check_icount_clock(argv[1]);
    check_serial_timers();
    check_rtc(argv[1], true);
    check_rtc(argv[1], false);
    WindowProbe saved = {.value = 42}, loaded = {0};
    MachineState first = {0}, second = {0};
    TimerProbe first_timer = {.expires = 0}, second_timer = {.expires = 2};
    UartProbe first_uart[2] = {{.irq = 4}, {.irq = 3}};
    UartProbe second_uart[2] = {{.irq = 4}, {.irq = 3}};
    create_machine(&first, &first_timer);
    create_machine(&second, &second_timer);

    register_uart(&first, UART0, &first_uart[0], 1843200);
    register_uart(&first, UART1, &first_uart[1], 1843200);
    register_uart(&second, UART1, &second_uart[1], 1843200);
    register_uart(&second, UART0, &second_uart[0], 1843200);

    io_bus_reset(&first.io);
    io_bus_reset(&second.io);
    *machine_ram_ptr(&first, TEST_BYTE, 1) = 'a';
    *machine_ram_ptr(&second, TEST_BYTE, 1) = 'b';
    assert(interp_run_until(first.cpu, 1, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(first_uart[0].count == 1 && first_uart[0].last_byte == 'a');
    assert(first_timer.count == 1 && !second_uart[0].count && !second_timer.count);
    assert(interp_run_until(second.cpu, 1, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(second_uart[0].count == 1 && second_uart[0].last_byte == 'b' && !second_timer.count);
    assert(interp_run_until(first.cpu, 0, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(first_uart[0].count == 1 && cpu_env(first.cpu)->pc == 1);

    queue_bytes(&first, UART0, "AX");
    queue_bytes(&first, UART1, "Y");
    queue_bytes(&second, UART1, "Z");
    assert(first_uart[0].pending && first_uart[1].pending);
    assert(first.line_count == 2 && first.lines[0].level && first.lines[1].level);
    assert(first.lines[0].assertions == 1 && first.lines[1].assertions == 1);
    assert(!second_uart[0].pending && second_uart[1].pending);
    register_windows(&first.io, &saved, false);
    assert(save_checkpoint(first.cpu, argv[1]) == 0);
    assert(saved.transfers == 1 && !saved.restored);
    machine_destroy(&first);

    assert(interp_run_until(second.cpu, 2, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(second_uart[0].count == 3 && second_uart[0].last_byte == 'b');
    assert(second_timer.count == 1);
    assert(!second_uart[0].pending && second_uart[1].pending);
    assert(read_uart(&second, UART1, UART_DATA) == 'Z' && !second_uart[1].pending);
    machine_destroy(&second);

    second_timer = (TimerProbe){.expires = UINT64_MAX};
    second_uart[0] = (UartProbe){.irq = 4};
    second_uart[1] = (UartProbe){.irq = 3};
    create_machine(&second, &second_timer);
    register_uart(&second, UART1, &second_uart[1], 1843200);
    register_uart(&second, UART0, &second_uart[0], 1843200);
    char directory[PATH_MAX];
    int length = snprintf(directory, sizeof(directory), "%s_icount_1", argv[1]);
    assert(length > 0 && (size_t)length < sizeof(directory));
    register_windows(&second.io, &loaded, true);
    /* Reject a different map before discarding RAM or loading a device. */
    uint8_t* byte = machine_ram_ptr(&second, TEST_BYTE, 1);
    *byte = 'b';
    second.address_space.regions[0].base = 0x2000;
    assert(restore_checkpoint(second.cpu, directory, true) == -EINVAL);
    assert(*byte == 'b' && !loaded.transfers);
    second.address_space.regions[0].base = 0;
    assert(restore_checkpoint(second.cpu, directory, true) == 0);
    assert(*byte == 'a');
    assert(loaded.value == 42 && loaded.transfers == 1 && loaded.restored == 1);
    assert(second_uart[0].pending && second_uart[1].pending);
    assert(second.lines[0].level && second.lines[1].level);
    assert(read_uart(&second, UART0, UART_DATA) == 'A' && second_uart[0].pending);
    assert(read_uart(&second, UART0, UART_DATA) == 'X' && !second_uart[0].pending);
    assert(second_uart[1].pending);
    assert(second.lines[0].level && !second.lines[1].level);
    assert(read_uart(&second, UART1, UART_DATA) == 'Y' && !second_uart[1].pending);
    assert(!second.lines[0].level && !second.lines[1].level);
    assert(cpu_env(second.cpu)->pc == 1);
    assert(interp_run_until(second.cpu, 1, NULL, NULL) == INTERP_STOP_BUDGET);
    assert(second_uart[0].count == 1 && second_uart[0].last_byte == 'a');

    /* A trailing byte invalidates the stream after all device payloads. */
    char file[PATH_MAX + sizeof("/checkpoint.bin")];
    snprintf(file, sizeof(file), "%s/checkpoint.bin", directory);
    FILE* stream = fopen(file, "ab");
    assert(stream && fputc(0, stream) == 0 && fclose(stream) == 0);
    assert(restore_checkpoint(second.cpu, directory, true) == -EINVAL);
    assert(loaded.transfers == 2 && loaded.restored == 1);
    queue_bytes(&second, UART0, "A");
    uint64_t saved_pc = cpu_env(second.cpu)->pc;
    machine_reset_devices(&second);
    assert(!second_uart[0].pending && !second_uart[1].pending);
    assert(!read_uart(&second, UART0, UART_IER));
    assert(cpu_env(second.cpu)->pc == saved_pc && *machine_ram_ptr(&second, TEST_BYTE, 1) == 'a');
    machine_destroy(&second);
}
