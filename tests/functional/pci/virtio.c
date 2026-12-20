/* A guest discovers and drives a two-queue modern VirtIO PCI function.
 * The backend deliberately completes queue 1 on a later poll. */
#include "host.h"
#include "hw/virtio/virtio-net.h"
#include "hw/virtio/virtio-pci.h"
#include "qemu/bswap.h"

#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_net.h>
#include <linux/virtio_pci.h>
#include <linux/virtio_ring.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    QUEUES = 2,
    DEPTH = 8,
    RAM_SIZE = 4096,
    RING_SIZE = 512,
    DESC = 0,
    AVAIL = 128,
    USED = 192,
    BUFFER = 320,
    READY = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER | VIRTIO_CONFIG_S_FEATURES_OK,
};

static const uint8_t config[] = {0x12, 0x34, 0x56, 0x78};
static uint64_t bar, common, device, notify, isr, msix, indirect;
static uint32_t stride;
static unsigned queue_size;
static uint8_t* ram;
static VirtioDevice* bound;
static bool pending;
static unsigned completed[QUEUES];

static VirtioResult request(void* opaque, VirtioRequest* req, uint32_t* used) {
    unsigned index = req->queue;
    assert(index < QUEUES && !req->out_num && req->in_num == 1);
    assert(req->features == (UINT64_C(1) << VIRTIO_F_VERSION_1));
    if (index && !pending) {
        pending = true;
        return VIRTIO_PENDING;
    }
    uint8_t value = 0x41 + index;
    *used = virtio_iov_write(req->in, req->in_num, 0, &value, 1);
    completed[index]++;
    return VIRTIO_COMPLETE;
}

static void bind_device(VirtioDevice* v) {
    bound = v;
}

static void reset_backend(void* opaque) {
    pending = false;
}

static void poll_dispatch(void* opaque, const IoPoll* poll) {
    if (pending) {
        virtio_process_queue(bound, 1);
        pending = false;
    }
}

static VirtioDevice test_device(void) {
    static const VirtioDeviceOps ops = {
        .kind = DEVICE_VIRTIO_NET,
        .id = VIRTIO_ID_NET,
        .queues = QUEUES,
        .queue_size = DEPTH,
        .request = request,
        .bind = bind_device,
        .reset = reset_backend,
        .poll_dispatch = poll_dispatch,
    };
    return (VirtioDevice){
        .ops = &ops,
        .config = config,
        .config_size = sizeof(config),
    };
}

static uint64_t region(unsigned type, unsigned length) {
    uint64_t cap = capability(PCI_CAP_ID_VNDR, type);
    unsigned offset = load(cap + VIRTIO_PCI_CAP_OFFSET, 4);
    assert(load(cap + VIRTIO_PCI_CAP_BAR, 1) == 0);
    assert(load(cap + VIRTIO_PCI_CAP_LENGTH, 4) >= length);
    if (type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
        assert(load(cap + VIRTIO_PCI_CAP_LEN, 1) == sizeof(struct virtio_pci_notify_cap));
        stride = load(cap + VIRTIO_PCI_NOTIFY_CAP_MULT, 4);
    } else {
        assert(load(cap + VIRTIO_PCI_CAP_LEN, 1) == sizeof(struct virtio_pci_cap));
    }
    return bar + offset;
}

static void discover(const uint8_t* expected) {
    assert(load(CFG + PCI_VENDOR_ID, 2) == 0x1af4);
    assert(load(CFG + PCI_DEVICE_ID, 2) == 0x1040 + VIRTIO_ID_NET);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    bar = load(CFG + PCI_BASE_ADDRESS_0, 4) & PCI_BASE_ADDRESS_MEM_MASK;
    common = region(VIRTIO_PCI_CAP_COMMON_CFG, 56);
    device = region(VIRTIO_PCI_CAP_DEVICE_CFG, sizeof(config));
    isr = region(VIRTIO_PCI_CAP_ISR_CFG, 1);
    notify = region(VIRTIO_PCI_CAP_NOTIFY_CFG, 2);
    msix = capability(PCI_CAP_ID_MSIX, 0);
    indirect = capability(PCI_CAP_ID_VNDR, VIRTIO_PCI_CAP_PCI_CFG);
    assert(load(indirect + VIRTIO_PCI_CAP_LEN, 1) == sizeof(struct virtio_pci_cfg_cap));
    assert(load(common + VIRTIO_PCI_COMMON_NUMQ, 2) == QUEUES);
    assert(load(device, 4) == (uint32_t)ldl_le_p(expected));
    assert(load(device + 2, 2) == lduw_le_p(expected + 2));
}

/* Select a BAR register for subsequent PCI_CFG_DATA access. */
static uint64_t select_register(unsigned bir, uint64_t address, uint32_t len) {
    store(indirect + VIRTIO_PCI_CAP_BAR, bir, 1);
    store(indirect + VIRTIO_PCI_CAP_OFFSET, address - bar, 4);
    store(indirect + VIRTIO_PCI_CAP_LENGTH, len, 4);
    return indirect + offsetof(struct virtio_pci_cfg_cap, pci_cfg_data);
}

static void test_indirect(void) {
    assert(load(select_register(0, device + 1, 1), 4) == 0x34);
    assert(load(select_register(0, device + 2, 2), 2) == 0x7856);
    uint64_t data = select_register(0, device, 4);
    io_port_write(&machine.io, CF8, 0x80000800 | (data - CFG), 4);
    assert(io_port_read(&machine.io, CFC, 4) == 0x78563412);

    uint64_t reg = common + VIRTIO_PCI_COMMON_Q_SELECT;
    select_register(0, reg, 2);
    io_port_write(&machine.io, CFC, 0xabcd0001, 4);
    assert(load(reg, 2) == 1);
    store(reg, 0, 2);
    assert(load(data, 2) == 0);

    /* Invalid windows may neither alias queue registers nor reach MSI-X. */
    assert(load(select_register(2, reg, 2), 4) == UINT32_MAX);
    store(data, 1, 2);
    assert(load(select_register(0, reg, 3), 4) == UINT32_MAX);
    store(data, 1, 4);
    assert(load(select_register(0, reg + 1, 2), 4) == UINT32_MAX);
    assert(load(select_register(0, bar + UINT32_MAX, 1), 4) == UINT32_MAX);
    assert(!load(reg, 2));
}

static void negotiate(void) {
    store(common + VIRTIO_PCI_COMMON_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER, 1);
    store(common + VIRTIO_PCI_COMMON_DFSELECT, 1, 4);
    assert(load(common + VIRTIO_PCI_COMMON_DF, 4) == 1);
    store(common + VIRTIO_PCI_COMMON_GFSELECT, 1, 4);
    store(select_register(0, common + VIRTIO_PCI_COMMON_GF, 4), 1, 4);
    store(common + VIRTIO_PCI_COMMON_STATUS, READY, 1);
    assert(load(common + VIRTIO_PCI_COMMON_STATUS, 1) == READY);
    store(common + VIRTIO_PCI_COMMON_GF, 0, 4);
    assert(load(common + VIRTIO_PCI_COMMON_GF, 4) == 1);
}

static uint64_t setup_queue(unsigned index) {
    uint64_t addr = RAM_BASE + index * RING_SIZE;
    uint8_t* ring = ram + index * RING_SIZE;
    memset(ring, 0, RING_SIZE);
    store(common + VIRTIO_PCI_COMMON_Q_SELECT, index, 2);
    assert(load(common + VIRTIO_PCI_COMMON_Q_SIZE, 2) == queue_size);
    assert(load(common + VIRTIO_PCI_COMMON_Q_MSIX, 2) == VIRTIO_MSI_NO_VECTOR);
    store(common + VIRTIO_PCI_COMMON_Q_SIZE, 4, 2);
    store(common + VIRTIO_PCI_COMMON_Q_SIZE, queue_size + 1, 2);
    assert(load(common + VIRTIO_PCI_COMMON_Q_SIZE, 2) == 4);
    store(common + VIRTIO_PCI_COMMON_Q_DESCLO, (uint32_t)(addr + DESC), 4);
    store(common + VIRTIO_PCI_COMMON_Q_DESCHI, (addr + DESC) >> 32, 4);
    store(common + VIRTIO_PCI_COMMON_Q_AVAILLO, addr + AVAIL, 8);
    store(common + VIRTIO_PCI_COMMON_Q_USEDLO, addr + USED, 8);
    store(common + VIRTIO_PCI_COMMON_Q_ENABLE, 1, 2);
    assert(load(common + VIRTIO_PCI_COMMON_Q_ENABLE, 2) == 1);
    store(common + VIRTIO_PCI_COMMON_Q_DESCLO, 0, 8); /* Frozen while enabled. */
    assert(load(common + VIRTIO_PCI_COMMON_Q_DESCLO, 8) == addr + DESC);

    struct vring_desc* desc = (void*)(ring + DESC);
    struct vring_avail* avail = (void*)(ring + AVAIL);
    stq_le_p(&desc->addr, addr + BUFFER);
    stl_le_p(&desc->len, 1);
    stw_le_p(&desc->flags, VRING_DESC_F_WRITE);
    stw_le_p(&avail->idx, 1);
    return notify + stride * load(common + VIRTIO_PCI_COMMON_Q_NOFF, 2);
}

static void test_vectors(void) {
    uint32_t info = load(msix + PCI_MSIX_TABLE, 4);
    uint64_t table = load(CFG + PCI_BASE_ADDRESS_0 + (info & 7) * 4, 4) & PCI_BASE_ADDRESS_MEM_MASK;
    table += info & PCI_MSIX_TABLE_OFFSET;
    assert((load(msix + PCI_MSIX_FLAGS, 2) & PCI_MSIX_FLAGS_QSIZE) == QUEUES);
    for (unsigned i = 0; i <= QUEUES; i++) {
        uint64_t entry = table + i * PCI_MSIX_ENTRY_SIZE;
        store(entry, MSG_ADDR, 8);
        store(entry + PCI_MSIX_ENTRY_DATA, 0xb0 + i, 4);
        store(entry + PCI_MSIX_ENTRY_VECTOR_CTRL, 0, 4);
    }
    store(msix + PCI_MSIX_FLAGS, PCI_MSIX_FLAGS_ENABLE, 2);

    negotiate();
    store(common + VIRTIO_PCI_COMMON_MSIX, 0, 2);
    uint64_t kick0 = setup_queue(0);
    store(common + VIRTIO_PCI_COMMON_Q_MSIX, QUEUES + 1, 2);
    assert(load(common + VIRTIO_PCI_COMMON_Q_MSIX, 2) == VIRTIO_MSI_NO_VECTOR);
    store(common + VIRTIO_PCI_COMMON_Q_MSIX, 2, 2);
    uint64_t kick1 = setup_queue(1);
    store(common + VIRTIO_PCI_COMMON_Q_MSIX, 1, 2);
    store(common + VIRTIO_PCI_COMMON_STATUS, READY | VIRTIO_CONFIG_S_DRIVER_OK, 1);

    /* Submit with queue 1 selected. Complete it later with queue 0 selected.
     * Each interrupt must be routed by the completed queue's own vector. */
    store(select_register(0, kick1, 2), 1, 2);
    assert(pending && !messages && !completed[1]);
    /* A deferred backend and a new doorbell can both arrive while DMA
     * is disabled. Neither may generate a descriptor fault or an IRQ. */
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    store(kick0, 0, 2);
    assert(!io_bus_poll(&machine.io, -1, 0));
    assert(!messages && !completed[0] && !completed[1]);
    assert(load(common + VIRTIO_PCI_COMMON_STATUS, 1) == (READY | VIRTIO_CONFIG_S_DRIVER_OK));
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(messages == 1 && message_data == 0xb2 && message_address == MSG_ADDR);
    assert(completed[0] == 1 && ram[BUFFER] == 'A');
    store(common + VIRTIO_PCI_COMMON_Q_SELECT, 0, 2);
    assert(load(common + VIRTIO_PCI_COMMON_Q_MSIX, 2) == 2);
    assert(!io_bus_poll(&machine.io, -1, 0));
    assert(messages == 2 && message_data == 0xb1);
    assert(completed[1] == 1 && ram[RING_SIZE + BUFFER] == 'B');

    /* A bad descriptor head signals the configuration vector. */
    struct vring_avail* avail = (void*)(ram + AVAIL);
    stw_le_p(&avail->ring[1], DEPTH);
    stw_le_p(&avail->idx, 2);
    store(kick0, 0, 2);
    assert(messages == 3 && message_data == 0xb0);
    assert(load(common + VIRTIO_PCI_COMMON_STATUS, 1) & VIRTIO_CONFIG_S_NEEDS_RESET);
    assert(!pins[1] && !load(isr, 1));
}

static void test_intx(void) {
    store(select_register(0, common + VIRTIO_PCI_COMMON_STATUS, 1), 0, 1);
    assert(!load(common + VIRTIO_PCI_COMMON_STATUS, 1));
    assert(load(common + VIRTIO_PCI_COMMON_MSIX, 2) == VIRTIO_MSI_NO_VECTOR);
    store(msix + PCI_MSIX_FLAGS, 0, 2);
    negotiate();
    uint64_t kick = setup_queue(0);
    store(common + VIRTIO_PCI_COMMON_STATUS, READY | VIRTIO_CONFIG_S_DRIVER_OK, 1);
    store(kick, 0, 2);
    assert(pins[1] && completed[0] == 2 && messages == 3);

    /* Selecting ISR is side-effect free until the data window is read. */
    uint64_t data = select_register(0, isr, 1);
    assert(pins[1]);
    assert(load(data, 1) == VIRTIO_NOTIFY_QUEUE);
    assert(!pins[1] && !load(isr, 1));
}

/* Leave one request waiting for the backend and another waiting for DMA. */
static void start_pending(void) {
    store(common + VIRTIO_PCI_COMMON_STATUS, 0, 1);
    negotiate();
    uint64_t kick0 = setup_queue(0);
    uint64_t kick1 = setup_queue(1);
    store(common + VIRTIO_PCI_COMMON_STATUS, READY | VIRTIO_CONFIG_S_DRIVER_OK, 1);
    store(kick1, 1, 2);
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    store(kick0, 0, 2);
    assert(pending && bound->queues[0].deferred && !pins[1]);
}

static void test_power(void) {
    uint64_t pmcsr = capability(PCI_CAP_ID_PM, 0) + PCI_PM_CTRL;
    unsigned done0 = completed[0], done1 = completed[1];
    start_pending();
    store(pmcsr, 3, 2);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(!bound->dma->enabled && !pins[1]);
    assert(!io_bus_poll(&machine.io, -1, 0));
    assert(pending && completed[0] == done0 && completed[1] == done1);

    /* Neither direct nor indirect PCI_CFG accesses may reset sleeping queues. */
    uint64_t status = common + VIRTIO_PCI_COMMON_STATUS;
    uint64_t data = select_register(0, status, 1);
    assert(load(status, 1) == UINT8_MAX && load(data, 4) == UINT32_MAX);
    store(status, 0, 1);
    store(data, 0, 1);
    store(pmcsr, 0, 2);
    assert(load(status, 1) == (READY | VIRTIO_CONFIG_S_DRIVER_OK));
    assert(bound->dma->enabled && pins[1] && completed[0] == done0 + 1);

    /* A sleeping function keeps its pending interrupt without driving INTx. */
    select_register(0, isr, 1);
    store(pmcsr, 3, 1);
    assert(!pins[1] && load(data, 1) == UINT8_MAX);
    store(pmcsr, 0, 1);
    assert(pins[1] && load(data, 1) == VIRTIO_NOTIFY_QUEUE && !pins[1]);
    assert(!io_bus_poll(&machine.io, -1, 0));
    assert(!pending && completed[1] == done1 + 1 && completed[0] == done0 + 1);
    assert(load(isr, 1) == VIRTIO_NOTIFY_QUEUE);
}

static void test_flr(void) {
    uint64_t ctrl = capability(PCI_CAP_ID_EXP, 0) + PCI_EXP_DEVCTL;
    uint32_t table = load(CFG + PCI_BASE_ADDRESS_2, 4);
    unsigned done0 = completed[0], done1 = completed[1];
    start_pending();
    store(ctrl, PCI_EXP_DEVCTL_BCR_FLR, 2);
    assert(!pending && !bound->dma->enabled && !bound->queues[0].deferred);
    assert(!bound->status && !bound->queues[0].ready && !bound->queues[1].ready);
    assert(!load(CFG + PCI_COMMAND, 2) && !pins[1]);
    assert(!(load(CFG + PCI_BASE_ADDRESS_0, 4) & PCI_BASE_ADDRESS_MEM_MASK));
    assert(!load(CFG + PCI_BASE_ADDRESS_2, 4));

    /* Restore the driver's mappings. Discarded work must never complete. */
    store(CFG + PCI_BASE_ADDRESS_0, bar, 4);
    store(CFG + PCI_BASE_ADDRESS_2, table, 4);
    discover(config);
    assert(!io_bus_poll(&machine.io, -1, 0));
    assert(completed[0] == done0 && completed[1] == done1);
    assert(!ram[BUFFER] && !ram[RING_SIZE + BUFFER]);
    negotiate();
    uint64_t kick = setup_queue(0);
    store(common + VIRTIO_PCI_COMMON_STATUS, READY | VIRTIO_CONFIG_S_DRIVER_OK, 1);
    store(kick, 0, 2);
    assert(ram[BUFFER] == 'A' && completed[0] == done0 + 1);
}

static void test_msix_pending_reset(void) {
    uint32_t table_info = load(msix + PCI_MSIX_TABLE, 4);
    uint64_t table = load(CFG + PCI_BASE_ADDRESS_0 + (table_info & 7) * 4, 4) &
                     PCI_BASE_ADDRESS_MEM_MASK;
    table += table_info & PCI_MSIX_TABLE_OFFSET;
    uint32_t pba_info = load(msix + PCI_MSIX_PBA, 4);
    uint64_t pba = load(CFG + PCI_BASE_ADDRESS_0 + (pba_info & 7) * 4, 4) &
                   PCI_BASE_ADDRESS_MEM_MASK;
    pba += pba_info & PCI_MSIX_PBA_OFFSET;

    store(common + VIRTIO_PCI_COMMON_STATUS, 0, 1);
    store(table, MSG_ADDR, 8);
    store(table + PCI_MSIX_ENTRY_DATA, 0xb0, 4);
    store(table + PCI_MSIX_ENTRY_VECTOR_CTRL, 0, 4);
    store(msix + PCI_MSIX_FLAGS, PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL, 2);

    negotiate();
    uint64_t kick = setup_queue(0);
    store(common + VIRTIO_PCI_COMMON_Q_MSIX, 0, 2);
    store(common + VIRTIO_PCI_COMMON_STATUS, READY | VIRTIO_CONFIG_S_DRIVER_OK, 1);
    store(kick, 0, 2);
    assert(load(pba, 8) == 1);

    /* A guest status reset discards pending MSI-X messages, but not the
     * programmed vector table. */
    store(common + VIRTIO_PCI_COMMON_STATUS, 0, 1);
    assert(!load(pba, 8));
    assert(load(table, 8) == MSG_ADDR && load(table + PCI_MSIX_ENTRY_DATA, 4) == 0xb0);
}

static void start_device(VirtioDevice v) {
    PCIHostConfig host = test_host();
    assert(machine_map_ram(&machine, RAM_BASE, RAM_SIZE));
    ram = machine_ram_ptr(&machine, RAM_BASE, RAM_SIZE);
    PCIBus* bus = pci_host_new(&machine, &host);
    queue_size = v.ops->queue_size;
    assert(ram && bus && virtio_pci_attach(bus, v) && pci_assign_bars(bus));
    io_bus_reset(&machine.io);
    discover(v.config);
}

static void test_net_reset(void) {
    int fd[2];
    VirtioDevice net;
    assert(!socketpair(AF_UNIX, SOCK_DGRAM, 0, fd));
    assert(virtio_net_init(&net, &(NetOptions){.fd = fd[0]}));
    close(fd[0]);
    start_device(net);

    /* Poll the host even during reset, but do not deliver those packets
     * when a new driver starts. */
    uint8_t frame[64] = {1};
    assert(send(fd[1], frame, sizeof(frame), 0) == sizeof(frame));
    assert(io_bus_poll(&machine.io, -1, 0) == 1);
    negotiate();
    uint64_t kick = setup_queue(0);
    struct vring_desc* desc = (void*)(ram + DESC);
    struct vring_used* used = (void*)(ram + USED);
    stl_le_p(&desc->len, RING_SIZE - BUFFER);
    store(common + VIRTIO_PCI_COMMON_STATUS, READY | VIRTIO_CONFIG_S_DRIVER_OK, 1);
    store(kick, 0, 2);
    assert(!lduw_le_p(&used->idx));

    /* An oversized host frame is not a valid non-GSO RX packet and must
     * not consume the guest RX descriptor. */
    uint8_t oversized[1519] = {3};
    assert(send(fd[1], oversized, sizeof(oversized), 0) == sizeof(oversized));
    assert(io_bus_poll(&machine.io, -1, 0) == 1);
    assert(!lduw_le_p(&used->idx));

    /* A running driver can temporarily suspend DMA without losing RX. */
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    frame[0] = 2;
    assert(send(fd[1], frame, sizeof(frame), 0) == sizeof(frame));
    assert(io_bus_poll(&machine.io, -1, 0) == 1);
    assert(!lduw_le_p(&used->idx));
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(lduw_le_p(&used->idx) == 1 && load(isr, 1) == VIRTIO_NOTIFY_QUEUE);
    assert(!memcmp(ram + BUFFER + sizeof(struct virtio_net_hdr_v1), frame, sizeof(frame)));
    close(fd[1]);
    machine_destroy(&machine);
}

int main(void) {
    start_device(test_device());
    test_indirect();
    test_vectors();
    test_intx();
    test_power();
    test_flr();
    test_msix_pending_reset();
    machine_destroy(&machine);
    test_net_reset();
    return 0;
}
