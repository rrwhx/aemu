/* Exercise an unmodified guest tt-kmd and run the same BRISC program as
 * the platform bridge test, this time through the PCIe DMA engines. */
#include "driver.h"
#include "../accelerator/wormhole-kernel.h"

/* POST and POLL traverse the driver's ARC message queue. */
static int message(int fd, unsigned code, unsigned arg, int success, unsigned expected) {
    struct tenstorrent_smc_msg msg = {
        .argsz = sizeof(msg),
        .flags = TENSTORRENT_SMC_MSG_POST,
        .message = {code, arg},
    };

    CHECK(!ioctl(fd, TENSTORRENT_IOCTL_SMC_MSG, &msg));
    msg.flags = TENSTORRENT_SMC_MSG_POLL;
    for (int i = 0; ioctl(fd, TENSTORRENT_IOCTL_SMC_MSG, &msg); i++) {
        CHECK(errno == EAGAIN && i < 5000);
        usleep(1000);
    }
    if (success) {
        CHECK(msg.message[0] == 0 && msg.message[1] == expected);
    } else {
        CHECK(msg.message[0] != 0);
    }
    return 0;
}

static void dma_address(volatile uint32_t* reg, uint64_t address) {
    reg[0] = address;
    reg[1] = address >> 32;
}

static int read_number(const char* path) {
    char text[32] = {0};
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, text, sizeof(text) - 1) > 0);
    CHECK(!close(fd));
    return atoi(text);
}

/* Send the DMA completion to the MSI endpoint configured by Linux, and
 * check that Linux counted one more interrupt on that exact vector. */
static int check_msi(const struct endpoint* dev, volatile uint32_t* dma) {
    char path[96];
    uint8_t config[PCI_CFG_SPACE_SIZE];
    snprintf(path, sizeof(path), "%s/irq", dev->sysfs);
    int irq = read_number(path);
    CHECK(irq > 0);
    snprintf(path, sizeof(path), "%s/config", dev->sysfs);
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, config, sizeof(config)) == sizeof(config));
    CHECK(!close(fd));
    uint16_t status;
    memcpy(&status, config + PCI_STATUS, sizeof(status));
    CHECK(!(status & (PCI_STATUS_SIG_TARGET_ABORT | PCI_STATUS_REC_MASTER_ABORT)));
    unsigned pos = config[PCI_CAPABILITY_LIST];
    for (unsigned i = 0; pos && config[pos] != PCI_CAP_ID_MSI; i++) {
        CHECK(i < 48 && pos <= sizeof(config) - 2);
        pos = config[pos + PCI_CAP_LIST_NEXT];
    }
    CHECK(pos && pos <= sizeof(config) - 16);
    const uint8_t* cap = config + pos;
    CHECK(cap[PCI_MSI_FLAGS] & PCI_MSI_FLAGS_ENABLE);
    CHECK(cap[PCI_MSI_FLAGS] & PCI_MSI_FLAGS_64BIT);
    uint64_t address;
    uint16_t data;
    memcpy(&address, cap + PCI_MSI_ADDRESS_LO, sizeof(address));
    memcpy(&data, cap + PCI_MSI_DATA_64, sizeof(data));

    snprintf(path, sizeof(path), "/sys/kernel/irq/%u/per_cpu_count", irq);
    int before = read_number(path);
    CHECK(before >= 0);
    dma_address(dma + 0x060 / 4, address);
    dma[0x070 / 4] = data;
    dma[0x010 / 4] = 0;
    for (int i = 0; read_number(path) == before; i++) {
        CHECK(i < 100);
        usleep(1000);
    }
    CHECK(read_number(path) == before + 1);
    puts("AEMU_WH_MSI_OK");
    return 0;
}

static int load_program(const struct endpoint* dev, const struct window* l1) {
    enum { RETURN = 512,
           DONE = 1024 };
#ifdef __i386__
    /* The kernel's 32-bit character device mmap limit excludes the large
     * tt-kmd offsets for BAR2 and DMA buffers. Use the PCI resource and
     * the driver's page pinning API for one physically contiguous page. */
    enum { BUFFER = 4096 };
    char path[96];
    snprintf(path, sizeof(path), "%s/resource2", dev->sysfs);
    int barfd = open(path, O_RDWR);
    CHECK(barfd >= 0);
    volatile uint32_t* dma = mmap(NULL, WINDOW, PROT_READ | PROT_WRITE, MAP_SHARED, barfd, 0);
    CHECK(dma != MAP_FAILED);
    CHECK(!close(barfd));
    volatile uint32_t* buf = mmap(NULL, BUFFER, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(buf != MAP_FAILED);
    struct tenstorrent_pin_pages pin = {
        .in.output_size_bytes = sizeof(pin.out),
        .in.flags = TENSTORRENT_PIN_PAGES_CONTIGUOUS,
        .in.virtual_address = (uintptr_t)buf,
        .in.size = BUFFER,
    };
    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_PIN_PAGES, &pin));
    uint64_t host = pin.out.physical_address;
#else
    enum { BUFFER = 65536 };
    struct tenstorrent_allocate_dma_buf alloc = {.in.requested_size = BUFFER};
    volatile uint32_t* dma = mmap(NULL, WINDOW, PROT_READ | PROT_WRITE, MAP_SHARED,
                                  dev->fd, dev->bar2);
    CHECK(dma != MAP_FAILED);
    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &alloc));
    CHECK(alloc.out.size == BUFFER);
    volatile uint32_t* buf = mmap(NULL, BUFFER, PROT_READ | PROT_WRITE, MAP_SHARED,
                                  dev->fd, alloc.out.mapping_offset);
    CHECK(buf != MAP_FAILED);
    uint64_t host = alloc.out.physical_address;
#endif
    uint32_t tile = l1->id * WINDOW;
    for (unsigned i = 0; i < sizeof(brisc) / sizeof(brisc[0]); i++) {
        buf[i] = brisc[i];
    }
    buf[DONE / 4] = 0;

    /* Read channel zero loads BRISC code from guest RAM into tile L1. */
    dma[0x02c / 4] = 1;
    dma[0x308 / 4] = sizeof(brisc);
    dma_address(dma + 0x30c / 4, host);
    dma_address(dma + 0x314 / 4, tile);
    dma_address(dma + 0x0cc / 4, host + DONE);
    dma[0x0dc / 4] = 1;
    dma[0x030 / 4] = 0;
    CHECK(buf[DONE / 4] == 1);
    CHECK(l1->mmio[0] == brisc[0]);

    /* Write channel zero returns the program to a separate RAM range. */
    dma[0x00c / 4] = 1;
    dma[0x208 / 4] = sizeof(brisc);
    dma_address(dma + 0x20c / 4, tile);
    dma_address(dma + 0x214 / 4, host + RETURN);
    dma_address(dma + 0x060 / 4, host + DONE);
    dma[0x070 / 4] = 2;
    dma[0x010 / 4] = 0;
    CHECK(buf[DONE / 4] == 2);
    for (unsigned i = 0; i < sizeof(brisc) / sizeof(brisc[0]); i++) {
        CHECK(buf[RETURN / 4 + i] == brisc[i]);
    }
    CHECK(!check_msi(dev, dma));
#ifdef __i386__
    struct tenstorrent_unpin_pages unpin = {.in.virtual_address = (uintptr_t)buf, .in.size = BUFFER};
    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_UNPIN_PAGES, &unpin));
#endif
    CHECK(!munmap((void*)buf, BUFFER));
    CHECK(!munmap((void*)dma, WINDOW));
    puts("AEMU_WH_DMA_OK");
    return 0;
}

static int compute(const struct endpoint* dev) {
    struct window l1, debug;
    CHECK(!map_window(dev, &l1, CORE_X, CORE_Y, 0));
    CHECK(!map_window(dev, &debug, CORE_X, CORE_Y, 0xffb00000));
    volatile uint32_t* regs = debug.mmio + 0x12000 / 4;
    CHECK(regs[0x1b0 / 4] == 0x47800);
    CHECK(!load_program(dev, &l1));
    regs[0x1b0 / 4] = 0x47000; /* SOFT_RESET_0, release BRISC. */
    for (int i = 0; l1.mmio[0x104 / 4] != 43; i++) {
        CHECK(i < 1000);
        usleep(1000);
    }
    CHECK(l1.mmio[0x100 / 4] == 42);
#ifndef __i386__
    /* The driver's NoC transfer also uses CONFIGURE_TLB internally. */
    struct tenstorrent_noc_io read = {
        .argsz = sizeof(read),
        .width = 4,
        .x = CORE_X,
        .y = CORE_Y,
        .addr = 0x104,
    };
    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_NOC_READ, &read));
    CHECK(read.value == 43);
#endif
    puts("AEMU_WH_BRISC_OK");

    /* Read the 8x16 result via DBG_ARRAY_RD_CMD and DBG_ARRAY_RD_DATA. */
    regs[0x60 / 4] = 1;
    for (unsigned row = 8; row < 16; row++) {
        uint32_t pair = row < 12 ? 0x00850084 : 0x00860085;
        for (unsigned col = 0; col < 8; col++) {
            regs[0x64 / 4] = 0x20000 | (col << 12) | row;
            CHECK(regs[0x6c / 4] == pair);
        }
    }
    regs[0x1b0 / 4] = 0x47800;
    puts("AEMU_WH_MVMUL_OK");
    CHECK(!unmap_window(dev->fd, &debug));
    CHECK(!unmap_window(dev->fd, &l1));
    return 0;
}

static int test(const struct endpoint* dev) {
    CHECK(!message(dev->fd, 0x90, 42, 1, 43));  /* TEST */
    CHECK(!message(dev->fd, 0x34, 0, 1, 1000)); /* GET_AICLK */
    CHECK(!message(dev->fd, 0x02, 0, 0, 0));    /* Unknown command */
    puts("AEMU_WH_SMC_OK");
    CHECK(read_number("/sys/class/tenstorrent/tenstorrent!0/tt_aiclk") == 1000);
    return compute(dev);
}

int main(void) {
    return run_test(test);
}
