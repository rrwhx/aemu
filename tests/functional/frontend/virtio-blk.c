/* Drive two split queues through MMIO and deliver their completions through a PLIC. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/block/virtio-blk.h"
#include "hw/core/platform.h"
#include "hw/virtio/virtio-mmio.h"
#include "hw/intc/riscv-plic.h"

#include <assert.h>
#include <dirent.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_mmio.h>
#include <linux/virtio_ring.h>

enum {
    DESC = 0x400,
    AVAIL = 0x600,
    USED = 0x800,
    REQ = 0xa00,
    DATA = 0xc00,
    STATUS = 0xe00,
    WIDTH = 4,
    QUEUE_SIZE = 8,
    SECTOR = 512,
    QUEUE_RAM_SIZE = 4096,
    PLIC = 0xc000000,
    PLIC_SIZE = 0x400000,
    PLIC_PENDING = PLIC + 0x1000,
    PLIC_ENABLE = PLIC + 0x2000,
    PLIC_CLAIM = PLIC + 0x200004,
};

static void set_irq(void* opaque, int n, int level) {
    *(bool*)opaque = level;
}

static void put(IoBus* bus, uint64_t address, uint32_t value) {
    assert(io_write(bus, IO_MMIO, address, value, WIDTH) == IO_OK);
}

static uint64_t get(IoBus* bus, uint64_t address) {
    uint64_t value;
    assert(io_read(bus, IO_MMIO, address, WIDTH, &value) == IO_OK);
    return value;
}

static void put_desc(struct vring_desc* entry, uint64_t address, uint32_t size,
                     uint16_t flags, uint16_t next) {
    stq_le_p(&entry->addr, address);
    stl_le_p(&entry->len, size);
    stw_le_p(&entry->flags, flags);
    stw_le_p(&entry->next, next);
}

static void setup_queue(MachineState* machine, uint64_t base, unsigned addr) {
    IoBus* bus = &machine->io;
    unsigned status = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER;
    put(bus, base + VIRTIO_MMIO_STATUS, status);
    put(bus, base + VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    put(bus, base + VIRTIO_MMIO_DRIVER_FEATURES, 1);
    status |= VIRTIO_CONFIG_S_FEATURES_OK;
    /* Status is an 8-bit field; upper bits are ignored. */
    put(bus, base + VIRTIO_MMIO_STATUS, status | 0x100);
    assert(get(bus, base + VIRTIO_MMIO_STATUS) == status);
    put(bus, base + VIRTIO_MMIO_QUEUE_NUM, QUEUE_SIZE);
    put(bus, base + VIRTIO_MMIO_QUEUE_NUM, UINT32_MAX); /* Ignore oversize writes. */
    put(bus, base + VIRTIO_MMIO_QUEUE_DESC_LOW, addr + DESC);
    put(bus, base + VIRTIO_MMIO_QUEUE_AVAIL_LOW, addr + AVAIL);
    put(bus, base + VIRTIO_MMIO_QUEUE_USED_LOW, addr + USED);
    put(bus, base + VIRTIO_MMIO_QUEUE_READY, 1);

    uint8_t* ram = machine_ram_ptr(machine, addr, QUEUE_RAM_SIZE);
    struct virtio_blk_outhdr* request = (void*)(ram + REQ);
    stl_le_p(&request->type, VIRTIO_BLK_T_IN);
    stq_le_p(&request->sector, 0);
    struct vring_desc* desc = (void*)(ram + DESC);
    put_desc(&desc[0], addr + REQ, sizeof(*request), VRING_DESC_F_NEXT, 1);
    put_desc(&desc[1], addr + DATA, SECTOR, VRING_DESC_F_NEXT | VRING_DESC_F_WRITE, 2);
    put_desc(&desc[2], addr + STATUS, 1, VRING_DESC_F_WRITE, 0);
    put(bus, base + VIRTIO_MMIO_STATUS, status | VIRTIO_CONFIG_S_DRIVER_OK);
}

static void submit_read(MachineState* machine, uint64_t base, unsigned addr,
                        unsigned count, uint8_t pattern) {
    uint8_t* ram = machine_ram_ptr(machine, addr, QUEUE_RAM_SIZE);
    struct vring_avail* avail = (void*)(ram + AVAIL);
    struct vring_used* used = (void*)(ram + USED);
    ram[STATUS] = 0xff;
    stw_le_p(&avail->idx, count);
    put(&machine->io, base + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    assert(lduw_le_p(&used->idx) == count);
    assert(ldl_le_p(&used->ring[count - 1].len) == SECTOR + 1);
    assert(ram[STATUS] == VIRTIO_BLK_S_OK);
    for (unsigned i = 0; i < SECTOR; i++) {
        assert(ram[DATA + i] == (uint8_t)(i ^ pattern));
    }
    assert(get(&machine->io, base + VIRTIO_MMIO_INTERRUPT_STATUS) == VIRTIO_MMIO_INT_VRING);
}

static void complete(IoBus* bus, IoResource device) {
    assert(get(bus, PLIC_CLAIM) == device.irq);
    put(bus, device.base + VIRTIO_MMIO_INTERRUPT_ACK, VIRTIO_MMIO_INT_VRING);
    put(bus, PLIC_CLAIM, device.irq);
    assert(get(bus, device.base + VIRTIO_MMIO_INTERRUPT_STATUS) == 0);
}

static unsigned open_fds(void) {
    DIR* dir = opendir("/proc/self/fd");
    assert(dir);
    unsigned count = 0;
    while (readdir(dir)) {
        count++;
    }
    closedir(dir);
    return count;
}

static bool attach_disk(MachineState* machine, IoResource resource, IRQState irq, const char* disk) {
    VirtioDevice dev;
    VirtioBlkConfig config = {.disk = {.file = disk, .readonly = true}};
    return virtio_blk_init(&dev, &config) && virtio_mmio_attach(machine, resource, irq, dev);
}

static void check_failed_attach(IoResource first, IoResource second,
                                const char* disk, const char* other, const char* missing) {
    MachineState machine = {0};
    IoBus* bus = &machine.io;
    bool irq_level = false;
    IRQState irq = {.handler = set_irq, .opaque = &irq_level, .target = "test"};
    unsigned initial_fds = open_fds();
    assert(attach_disk(&machine, first, irq, disk));
    assert(open_fds() == initial_fds + 1);

    /* Fail both before opening the second backend and after opening it. */
    assert(!attach_disk(&machine, second, irq, missing));
    assert(errno == ENOENT && open_fds() == initial_fds + 1);
    assert(!attach_disk(&machine, first, irq, other));
    assert(machine.line_count == 1 && machine.lines[0].sink.n == first.irq);
    assert(errno == EEXIST && open_fds() == initial_fds + 1);
    assert(bus->device_count == 1 && io_region_count(bus) == 1);
    machine_destroy(&machine);
    assert(bus->device_count == 0 && io_region_count(bus) == 0);
    assert(open_fds() == initial_fds);
}

int main(int argc, char** argv) {
    assert(argc == 4);
    IoResource first = {0x10001000, PLATFORM_MMIO_SIZE, 5};
    IoResource second = {first.base + first.size, PLATFORM_MMIO_SIZE, 6};
    check_failed_attach(first, second, argv[1], argv[2], argv[3]);

    MachineState machine = {0};
    assert(machine_map_ram(&machine, 0, 2 * QUEUE_RAM_SIZE));
    IoBus* bus = &machine.io;
    bool machine_irq = false, supervisor_irq = false;
    IRQState machine_output = {.handler = set_irq, .opaque = &machine_irq};
    IRQState supervisor_output = {.handler = set_irq, .opaque = &supervisor_irq};
    PlicState* plic = riscv_plic_init(machine_output, supervisor_output);
    assert(plic && io_register_device(bus, IO_MMIO, (IoResource){PLIC, PLIC_SIZE},
                                      plic, &riscv_plic_io_ops));
    IRQState irq = {.handler = riscv_plic_set_irq, .opaque = plic, .target = "plic"};
    unsigned initial_fds = open_fds();
    assert(attach_disk(&machine, first, irq, argv[1]));
    assert(attach_disk(&machine, second, irq, argv[2]));
    assert(machine.line_count == 2 && !strcmp(machine.lines[0].source, "virtio-blk-mmio"));
    io_bus_reset(bus);
    assert(open_fds() == initial_fds + 2);

    assert(io_has_resource(bus, IO_MMIO, first));
    IoResource wrong_irq = first;
    wrong_irq.irq++;
    assert(!io_has_resource(bus, IO_MMIO, wrong_irq));
    uint64_t ignored;
    assert(get(bus, first.base + VIRTIO_MMIO_MAGIC_VALUE) == 0x74726976);
    assert(io_read(bus, IO_MMIO, first.base, 1, &ignored) == IO_ACCESS_ERROR);
    assert(io_read(bus, IO_MMIO, second.base + second.size, WIDTH, &ignored) == IO_UNMAPPED);
    assert(get(bus, first.base + VIRTIO_MMIO_CONFIG) == 8);
    assert(get(bus, second.base + VIRTIO_MMIO_CONFIG) == 16);
    /* VirtIO 1.2: device config fields use width-matched aligned accesses. */
    assert(io_write(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG, 0, 1) == IO_OK);
    assert(io_write(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG + 2, 0, 2) == IO_OK);
    assert(io_write(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG + 4, 0, 4) == IO_OK);
    assert(io_write(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG + 1, 0, 2) == IO_ACCESS_ERROR);
    assert(io_write(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG + 2, 0, 4) == IO_ACCESS_ERROR);
    assert(io_write(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG, 0, 8) == IO_ACCESS_ERROR);
    assert(io_write(bus, IO_MMIO, first.base + VIRTIO_MMIO_STATUS, 0, 1) == IO_ACCESS_ERROR);
    assert(io_read(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG, 1, &ignored) == IO_OK);
    assert(io_read(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG + 2, 2, &ignored) == IO_OK);
    assert(io_read(bus, IO_MMIO, first.base + VIRTIO_MMIO_CONFIG + 1, 2, &ignored) == IO_ACCESS_ERROR);

    put(bus, PLIC + 4 * first.irq, 2);
    put(bus, PLIC + 4 * second.irq, 1);
    put(bus, PLIC_ENABLE, (1u << first.irq) | (1u << second.irq));
    setup_queue(&machine, first.base, 0);
    assert(get(bus, second.base + VIRTIO_MMIO_STATUS) == 0);
    setup_queue(&machine, second.base, QUEUE_RAM_SIZE);
    submit_read(&machine, first.base, 0, 1, 0x5a);
    assert(get(bus, second.base + VIRTIO_MMIO_INTERRUPT_STATUS) == 0);
    submit_read(&machine, second.base, QUEUE_RAM_SIZE, 1, 0xa5);
    assert(machine_irq && !supervisor_irq);
    assert(machine.lines[0].level && machine.lines[1].level);
    assert(get(bus, PLIC_PENDING) == ((1u << first.irq) | (1u << second.irq)));

    complete(bus, first);
    assert(!machine.lines[0].level && machine.lines[1].level);
    assert(machine_irq && get(bus, PLIC_PENDING) == (1u << second.irq));
    assert(get(bus, second.base + VIRTIO_MMIO_INTERRUPT_STATUS) == VIRTIO_MMIO_INT_VRING);
    complete(bus, second);
    assert(!machine_irq && !supervisor_irq && get(bus, PLIC_CLAIM) == 0);

    submit_read(&machine, first.base, 0, 2, 0x5a);
    assert(machine.lines[0].level && machine.lines[0].assertions == 2);
    /* A zero low byte resets even when upper bits are set. */
    put(bus, first.base + VIRTIO_MMIO_STATUS, 0x100);
    assert(!machine.lines[0].level && !get(bus, first.base + VIRTIO_MMIO_INTERRUPT_STATUS));
    assert(!get(bus, first.base + VIRTIO_MMIO_QUEUE_READY));
    assert(get(bus, second.base + VIRTIO_MMIO_QUEUE_READY));
    complete(bus, first);
    submit_read(&machine, second.base, QUEUE_RAM_SIZE, 2, 0xa5);
    assert(machine_irq && machine.lines[1].level);
    io_bus_reset(bus);
    assert(!machine_irq && !supervisor_irq && !machine.lines[1].level);
    assert(!get(bus, PLIC_PENDING) && !get(bus, second.base + VIRTIO_MMIO_STATUS));
    assert(open_fds() == initial_fds + 2);
    setup_queue(&machine, first.base, 0);
    submit_read(&machine, first.base, 0, 1, 0x5a);
    machine_destroy(&machine);
    assert(bus->device_count == 0 && io_region_count(bus) == 0);
    assert(open_fds() == initial_fds);
}
