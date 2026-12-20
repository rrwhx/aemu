/* Program the NVMe controller through its real PCI configuration and BARs.
 * All queues, list pages and data buffers are above 4 GiB. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/nvme/nvme.h"
#include "hw/pci/pci.h"
#include "../device-clock.h"
#include <linux/pci_regs.h>
#include <assert.h>

#define RAM UINT64_C(0x120000000)
#define MSG UINT64_C(0x1fee00000)
enum {
    ECAM = 0x10000000,
    CFG = ECAM + (1 << 15),
    ASQ = 0,
    ACQ = 0x1000,
    SQ1 = 0x2000,
    CQ1 = 0x3000,
    SQ2 = 0x4000,
    CC = 0x14,
    CSTS = 0x1c,
    AQA = 0x24,
    ASQ_REG = 0x28,
    ACQ_REG = 0x30,
    DB = 0x1000,
};
static MachineState machine;
static uint8_t* ram;
static uint64_t bar, table, pba;
static unsigned interrupts, message;
static bool line;
static unsigned tail[3], head[2], phase[2];

static void intx(void* opaque, int pin, int level) {
    assert(pin == 1);
    line = level;
}

static void msi(void* opaque, uint64_t address, uint32_t data) {
    assert(address == MSG);
    interrupts++;
    message = data;
}

static void put(uint64_t address, unsigned size, uint64_t value) {
    assert(io_write(&machine.io, IO_MMIO, address, value, size) == IO_OK);
}

static uint64_t get(uint64_t address, unsigned size) {
    uint64_t value;
    assert(io_read(&machine.io, IO_MMIO, address, size, &value) == IO_OK);
    return value;
}

static unsigned capability(uint8_t id) {
    unsigned off = get(CFG + PCI_CAPABILITY_LIST, 1);
    for (unsigned i = 0; off && i < 48; i++) {
        if (get(CFG + off, 1) == id) {
            return CFG + off;
        }
        off = get(CFG + off + 1, 1);
    }
    assert(0);
}

static uint64_t get_bar(unsigned index) {
    uint64_t off = CFG + PCI_BASE_ADDRESS_0 + 4 * index;
    assert((get(off, 4) & 15) == PCI_BASE_ADDRESS_MEM_TYPE_64);
    return (get(off, 4) & ~15ull) | (get(off + 4, 4) << 32);
}

static void enable_controller(void) {
    memset(head, 0, sizeof(head));
    memset(tail, 0, sizeof(tail));
    phase[0] = phase[1] = 1;
    put(bar + AQA, 4, 0x00030003); /* Four entries in each admin ring. */
    put(bar + ASQ_REG, 8, RAM + ASQ);
    put(bar + ACQ_REG, 8, RAM + ACQ);
    put(bar + CC, 4, 0x460001);
    assert(get(bar + CSTS, 4) == 1);
}

static void start(char* path, bool readonly) {
    PCIHostConfig host = {
        .ecam = ECAM,
        .mmio = {UINT64_C(0x200000000), 1 << 20},
        .msi = msi,
    };
    for (unsigned i = 0; i < 4; ++i) {
        host.intx[i] = (IRQState){.handler = intx, .target = "intx", .n = i};
    }
    assert(machine_map_ram(&machine, RAM, 1 << 20));
    ram = machine_ram_ptr(&machine, RAM, 1 << 20);
    PCIBus* bus = pci_host_new(&machine, &host);
    BlockOptions disk = {.file = path, .readonly = readonly};
    assert(ram && bus && nvme_attach(bus, &disk, NULL) && pci_assign_bars(bus));
    assert(machine_validate_address_space(&machine));
    io_bus_reset(&machine.io);
    assert(get(CFG + PCI_CLASS_REVISION, 4) >> 8 == 0x010802);
    bar = get_bar(0);
    assert(bar >> 32);
    put(CFG + PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    assert(get(bar + 8, 4) == 0x10400);
    assert(get(bar, 8) & (1ull << 37));
    enable_controller();
}

static void drain(void) {
    for (unsigned i = 0; i < 32; i++) {
        if (!machine.events.head) {
            return;
        }
        event_loop_dispatch(&machine.events);
    }
    assert(0); /* A full CQ or an outstanding AER must not spin. */
}

/* Each test SQ has four entries. The host chooses CIDs independently. */
static void enqueue(unsigned sq, unsigned cid, unsigned op, uint64_t p1, uint64_t p2,
                    unsigned cdw10, unsigned cdw11, unsigned cdw12) {
    static const unsigned bases[] = {ASQ, SQ1, SQ2};
    uint8_t* entry = ram + bases[sq] + tail[sq] * 64;
    memset(entry, 0, 64);
    stw_le_p(entry, op); /* Includes the flags byte */
    stw_le_p(entry + 2, cid);
    stl_le_p(entry + 4, sq ? 1 : op == 2 ? UINT32_MAX
                                         : 0);
    stq_le_p(entry + 24, p1);
    stq_le_p(entry + 32, p2);
    stl_le_p(entry + 40, cdw10);
    stl_le_p(entry + 44, cdw11);
    stl_le_p(entry + 48, cdw12);
    tail[sq] = (tail[sq] + 1) & 3;
    put(bar + DB + 8 * sq, 4, tail[sq]);
}

static void submit(unsigned sq, unsigned cid, unsigned op, uint64_t p1, uint64_t p2,
                   unsigned cdw10, unsigned cdw11, unsigned cdw12) {
    enqueue(sq, cid, op, p1, p2, cdw10, cdw11, cdw12);
    drain();
}

static unsigned completion(unsigned sq, unsigned cid, unsigned status) {
    /* Both I/O SQs feed a single two-entry CQ, which can hold one CQE. */
    unsigned cq = sq != 0;
    const uint8_t* entry = ram + (cq ? CQ1 : ACQ) + head[cq] * 16;
    assert(lduw_le_p(entry + 10) == sq);
    assert(lduw_le_p(entry + 12) == cid);
    assert(lduw_le_p(entry + 14) == (status << 1 | phase[cq]));
    unsigned value = ldl_le_p(entry);
    if (++head[cq] == (cq ? 2 : 4)) {
        head[cq] = 0;
        phase[cq] ^= 1;
    }
    put(bar + DB + 8 * cq + 4, 4, head[cq]);
    drain();
    return value;
}

static void test_admin(void) {
    /* A misaligned Identify spans two guest pages. */
    put(bar + 0x0c, 4, 1); /* mask vector 0 */
    submit(0, 42, 6, RAM + 0x6800, RAM + 0x7000, 1, 0, 0);
    assert(!line && !memcmp(ram + 0x6800 + 24, "AEMU NVMe", 9));
    assert(lduw_le_p(ram + 0x6800) == get(CFG + PCI_VENDOR_ID, 2));
    assert(lduw_le_p(ram + 0x6802) == get(CFG + PCI_SUBSYSTEM_VENDOR_ID, 2));
    assert(!memcmp(ram + 0x6804, "AEMU00000008", 12));
    put(bar + 0x10, 4, 1);
    assert(line);
    completion(0, 42, 0);
    assert(!line);

    unsigned cap = capability(PCI_CAP_ID_MSI);
    put(cap + PCI_MSI_ADDRESS_LO, 4, (uint32_t)MSG);
    put(cap + PCI_MSI_ADDRESS_HI, 4, MSG >> 32);
    put(cap + PCI_MSI_DATA_64, 2, 0x54);
    put(cap + PCI_MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
    put(bar + 0x0c, 4, 1);
    submit(0, 43, 9, 0, 0, 7, 0x10001, 0); /* Set Features, Number of Queues */
    assert(!line && interrupts == 0);
    put(bar + 0x10, 4, 1);
    assert(!line && interrupts == 1 && message == 0x54);
    /* Recompute the wired level for a CQ with an unread completion. */
    put(cap + PCI_MSI_FLAGS, 2, 0);
    assert(line);
    put(cap + PCI_MSI_FLAGS, 2, PCI_MSI_FLAGS_ENABLE);
    assert(!line && interrupts == 1);
    assert(completion(0, 43, 0) == 0x10001);
    submit(0, 44, 0x0c, 0, 0, 0, 0, 0); /* Deferred async event */
    assert(interrupts == 1);
    submit(0, 45, 8, 0, 0, 44 << 16, 0, 0); /* Abort the outstanding AER */
    assert(!completion(0, 45, 0));
    completion(0, 44, 7);
    assert(interrupts == 3);
    put(cap + PCI_MSI_FLAGS, 2, 0);
}

static void create_queue_pair(unsigned vector) {
    submit(0, 1, 5, RAM + CQ1, 0, 0x10001, (vector << 16) | 3, 0);
    completion(0, 1, 0);
    submit(0, 2, 1, RAM + SQ1, 0, 0x30001, 0x10001, 0);
    completion(0, 2, 0);
}

static void setup_msix(void) {
    unsigned cap = capability(PCI_CAP_ID_MSIX);
    uint32_t t = get(cap + PCI_MSIX_TABLE, 4);
    uint32_t p = get(cap + PCI_MSIX_PBA, 4);
    table = get_bar(t & 7) + (t & ~7u);
    pba = get_bar(p & 7) + (p & ~7u);
    for (unsigned i = 0; i < 2; ++i) {
        put(table + i * 16, 8, MSG);
        put(table + i * 16 + 8, 4, 0x60 + i);
        put(table + i * 16 + 12, 4, i); /* Leave vector 1 masked. */
    }
    put(cap + PCI_MSIX_FLAGS, 2, PCI_MSIX_FLAGS_ENABLE);
    create_queue_pair(1);
    assert(message == 0x60 && !line);
    submit(0, 3, 1, RAM + SQ2, 0, 0x30002, 0x10001, 0);
    completion(0, 3, 0);
    submit(0, 4, 4, 0, 0, 1, 0, 0); /* Delete CQ still in use */
    completion(0, 4, 0x410c);

    /* The interrupt vector is the low half of CDW11. Coalescing disable
     * (bit 16) defaults to set only on the admin vector. */
    submit(0, 5, 10, 0, 0, 9, 0, 0);
    assert(completion(0, 5, 0) == 0x10000);
    submit(0, 6, 10, 0, 0, 9, 0x10001, 0);
    assert(completion(0, 6, 0) == 1);
    submit(0, 7, 9, 0, 0, 9, 0x10001, 0);
    completion(0, 7, 0);
    submit(0, 8, 10, 0, 0, 9, 1, 0);
    assert(completion(0, 8, 0) == 0x10001);
    submit(0, 9, 10, 0, 0, 0x109, 1, 0); /* Default value */
    assert(completion(0, 9, 0) == 1);
}

static void test_temperature(void) {
    submit(0, 50, 10, 0, 0, 4, 0, 0);
    assert(completion(0, 50, 0) == 343);
    submit(0, 51, 9, 0, 0, 11, 2, 0); /* Enable SMART temperature events. */
    completion(0, 51, 0);
    for (unsigned sel = 0; sel <= 1; ++sel) {
        unsigned threshold = sel << 20;
        unsigned restore = sel ? 0 : 343;
        submit(0, 52, 12, 0, 0, 0, 0, 0); /* AER */
        submit(0, 53, 9, 0, 0, 4, threshold | 300, 0);
        completion(0, 53, 0);
        assert(completion(0, 52, 0) == 0x20101);
        submit(0, 54, 10, 0, 0, 4, threshold, 0);
        assert(completion(0, 54, 0) == 300);
        submit(0, 55, 2, RAM + 0x6000, 0, (127 << 16) | 2, 0, 0);
        completion(0, 55, 0);
        assert(ram[0x6000] == 2 && lduw_le_p(ram + 0x6001) == 300);
        submit(0, 56, 9, 0, 0, 4, threshold | restore, 0);
        completion(0, 56, 0);
        submit(0, 57, 2, RAM + 0x6000, 0, (127 << 16) | 2, 0, 0);
        completion(0, 57, 0);
        assert(!ram[0x6000]);
    }
}

static void test_event_mask(void) {
    submit(0, 60, 12, 0, 0, 0, 0, 0);
    put(bar + DB + 8 * 15, 4, 1); /* No such doorbell */
    drain();
    assert(completion(0, 60, 0) == 0x10000);
    submit(0, 61, 12, 0, 0, 0, 0, 0);

    /* Neither a retained read nor a rejected offset unmasks the event. */
    submit(0, 62, 2, RAM + 0x6000, 0, (1 << 15) | 1, 0, 0);
    completion(0, 62, 0);
    submit(0, 63, 2, RAM + 0x6000, 0, 1, 0, 64);
    completion(0, 63, 0x4002);
    submit(0, 64, 2, RAM + 0x6000, 0, 2, 0, 512);
    completion(0, 64, 0x4002);
    unsigned before = interrupts;
    put(bar + DB, 4, 99);
    drain();
    assert(interrupts == before);

    /* Only the last dword is in range. The next event can now fire. */
    memset(ram + 0x6000, 0xee, 8);
    submit(0, 65, 2, RAM + 0x6000, 0, (1 << 16) | 1, 0, 60);
    completion(0, 65, 0);
    assert(!ldl_le_p(ram + 0x6000) && ldl_le_p(ram + 0x6004) == 0xeeeeeeee);
    put(bar + DB, 4, 99); /* Invalid doorbell value */
    drain();
    assert(completion(0, 61, 0) == 0x10100);
}

static void test_io(void) {
    /* An offset PRP1 and a PRP2 list starting 16 bytes before a page
     * boundary force a link to the next list page. */
    const unsigned parts[] = {0x8200, 0xa000, 0xc000, 0xd000};
    const unsigned bytes[] = {3584, 4096, 4096, 512};
    for (unsigned i = 0; i < 4; ++i) {
        memset(ram + parts[i], 0x31 + i, bytes[i]);
    }
    stq_le_p(ram + 0x9ff0, RAM + parts[1]);
    stq_le_p(ram + 0x9ff8, RAM + 0xb000);
    stq_le_p(ram + 0xb000, RAM + parts[2]);
    stq_le_p(ram + 0xb008, RAM + parts[3]);
    unsigned before = interrupts;
    submit(1, 20, 1, RAM + parts[0], RAM + 0x9ff0, 0, 0, 23);
    assert(interrupts == before && get(pba, 8) == 2);
    /* SQ2 cannot complete while CQ1 is full. */
    submit(2, 21, 0x4002, RAM + 0xe000, 12288, 0, 0, 23);
    assert(!ram[0xe000]);
    put(table + 16 + 12, 4, 0);
    assert(interrupts == before + 1 && message == 0x61 && get(pba, 8) == 0);
    completion(1, 20, 0);
    assert(interrupts == before + 2 && message == 0x61);
    completion(2, 21, 0);
    for (unsigned i = 0, offset = 0; i < 4; ++i) {
        assert(!memcmp(ram + parts[i], ram + 0xe000 + offset, bytes[i]));
        offset += bytes[i];
    }

    /* Reject a bad final page before touching any part of the disk. */
    ram[parts[0]] ^= 1;
    stq_le_p(ram + 0xb008, RAM + parts[3] + 1);
    submit(1, 22, 1, RAM + parts[0], RAM + 0x9ff0, 0, 0, 23);
    completion(1, 22, 0x4013);
    submit(2, 23, 0x4005, RAM + 0xe000, 12288, 0, 0, 23);
    completion(2, 23, 0);

    /* A descriptor segment, a linked last segment and a cyclic list. */
    stq_le_p(ram + 0x12000, RAM + 0xe000);
    stl_le_p(ram + 0x12008, 256);
    stq_le_p(ram + 0x12010, RAM + 0x13000);
    stq_le_p(ram + 0x12018, (0x30ull << 56) | 16);
    stq_le_p(ram + 0x13000, RAM + 0xe100);
    stl_le_p(ram + 0x13008, 256);
    submit(1, 24, 0x4005, RAM + 0x12000, (0x20ull << 56) | 32, 0, 0, 0);
    completion(1, 24, 0);
    stq_le_p(ram + 0x13000, RAM + 0x13000);
    stq_le_p(ram + 0x13008, (0x20ull << 56) | 16);
    submit(1, 25, 0x4002, RAM + 0x13000, (0x20ull << 56) | 16, 0, 0, 0);
    completion(1, 25, 0x400e);
    submit(2, 26, 2, bar, 0, 0, 0, 0);
    completion(2, 26, 0x4004); /* DMA to MMIO is refused. */

    /* Unmapped PRPs and an SGL extending past RAM must fail in both directions. */
    uint64_t end = RAM + machine.ram_size;
    submit(1, 27, 2, end, 0, 0, 0, 0);
    completion(1, 27, 0x4004);
    submit(1, 28, 0x4001, end - 256, 512, 0, 0, 0);
    completion(1, 28, 0x4004);
    submit(1, 29, 5, RAM - 4096, 0, 0, 0, 0);
    completion(1, 29, 0x4004);
}

static void test_power(void) {
    unsigned pm = capability(PCI_CAP_ID_PM) + PCI_PM_CTRL;
    unsigned before = interrupts;
    assert(get(pm, 2) & PCI_PM_CTRL_NO_SOFT_RESET);
    enqueue(1, 70, 2, RAM + 0x5000, 0, 0, 0, 0);
    assert(machine.events.head);
    put(pm, 2, 3); /* Enter D3hot between ringing the doorbell and fetching the SQE. */
    assert((get(pm, 2) & PCI_PM_CTRL_STATE_MASK) == 3);
    assert(get(bar + CSTS, 4) == UINT32_MAX);
    put(bar + CC, 4, 0); /* Ignored while the BAR is not decoded. */
    assert(!machine.events.head);
    now += 100;
    event_loop_dispatch(&machine.events);
    assert(interrupts == before && !line && !ram[0x5000]);

    put(pm, 2, 0); /* D0 resumes the same command and MSI-X routing. */
    assert(get(bar + CSTS, 4) == 1);
    drain();
    assert(interrupts == before + 1 && message == 0x61 && ram[0x5000] == 0x31);
    completion(1, 70, 0);
}

static void test_flr(void) {
    unsigned exp = capability(PCI_CAP_ID_EXP);
    unsigned msix = capability(PCI_CAP_ID_MSIX);
    unsigned before = interrupts;
    assert(get(exp + PCI_EXP_DEVCAP, 4) & PCI_EXP_DEVCAP_FLR);
    put(table + 16 + 12, 4, 1); /* Leave a masked completion pending. */
    submit(1, 71, 2, RAM + 0x5000, 0, 0, 0, 0);
    completion(1, 71, 0);
    assert(get(pba, 8) == 2);
    memset(ram + 0x5000, 0xab, 512);
    enqueue(1, 72, 1, RAM + 0x5000, 0, 0, 0, 0); /* Unfetched overwrite of LBA 0. */
    assert(machine.events.head);
    uint64_t msix_bar = get_bar(4);
    put(exp + PCI_EXP_DEVCTL, 2, PCI_EXP_DEVCTL_BCR_FLR);
    assert(!(get(exp + PCI_EXP_DEVCTL, 2) & PCI_EXP_DEVCTL_BCR_FLR));
    assert(!(get(CFG + PCI_COMMAND, 2) & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)));
    assert(!(get(msix + PCI_MSIX_FLAGS, 2) & PCI_MSIX_FLAGS_ENABLE));
    assert(!get_bar(0) && !get_bar(4));
    assert(!machine.events.head);
    assert(interrupts == before && !line);

    /* Restore the PCI resources and reinitialize the same controller. */
    put(CFG + PCI_BASE_ADDRESS_0, 4, bar);
    put(CFG + PCI_BASE_ADDRESS_1, 4, bar >> 32);
    put(CFG + PCI_BASE_ADDRESS_4, 4, msix_bar);
    put(CFG + PCI_BASE_ADDRESS_5, 4, msix_bar >> 32);
    put(CFG + PCI_COMMAND, 2, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    assert(!get(pba, 8) && !get(table, 8) && get(table + 12, 4) == 1);
    assert(!get(bar + CC, 4) && !get(bar + CSTS, 4) && !get(bar + AQA, 4));
    assert(!get(bar + ASQ_REG, 8) && !get(bar + ACQ_REG, 8));
    enable_controller();
    create_queue_pair(0);
    submit(1, 73, 2, RAM + 0x5000, 0, 0, 0, 0);
    assert(line && interrupts == before);
    completion(1, 73, 0);
    assert(!line && ram[0x5000] == 0x31); /* No write survived FLR. */
}

static void test_readonly(char* path) {
    start(path, true);
    create_queue_pair(0);
    submit(1, 3, 1, RAM + 0x8000, 0, 0, 0, 0);
    completion(1, 3, 0x4182); /* Write to read-only media */
    submit(1, 4, 8, 0, 0, 0, 0, 0);
    completion(1, 4, 0x4182);
    submit(1, 5, 2, RAM + 0x8000, 0, 0, 0, 0);
    completion(1, 5, 0);
    assert(ram[0x8000] == 0x31);

    /* Config changes revoke access to existing queues as well as payloads. */
    put(CFG + PCI_COMMAND, 2, PCI_COMMAND_MEMORY);
    submit(1, 6, 2, RAM + 0x9000, 0, 0, 0, 0);
    assert(get(bar + CSTS, 4) & 2);
    assert(!ram[0x9000] && !line);
    machine_destroy(&machine);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    start(argv[1], false);
    test_admin();
    setup_msix();
    test_temperature();
    test_event_mask();
    test_io();
    test_power();
    /* Clearing SHN restarts work that had not yet reached the controller. */
    unsigned before = interrupts;
    enqueue(1, 42, 0, 0, 0, 0, 0, 0);
    put(bar + CC, 4, 0x464001);
    drain();
    assert(get(bar + CSTS, 4) == 9);
    assert(before == interrupts);
    put(bar + CC, 4, 0x460001);
    drain();
    assert(get(bar + CSTS, 4) == 1);
    assert(interrupts == before + 1 && message == 0x61);
    completion(1, 42, 0);
    test_flr();
    put(bar + CC, 4, 0);
    assert(!get(bar + CSTS, 4) && !line);
    put(bar + CC, 4, 0x460001);
    assert(get(bar + CSTS, 4) == 1);
    io_bus_reset(&machine.io);
    assert(get(bar + ASQ_REG, 8) == 0);
    machine_destroy(&machine);
    test_readonly(argv[1]);
    return 0;
}
