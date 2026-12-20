/* Shared by the Wormhole PCIe guest tests. */
#ifndef AEMU_TEST_WORMHOLE_DRIVER_H
#define AEMU_TEST_WORMHOLE_DRIVER_H

#include <nolibc.h>
#include <sys/syscall.h>
#include <linux/pci_regs.h>
#include <linux/reboot.h>
#include "ioctl.h"

#define CHECK(expr)                                                     \
    do {                                                                \
        if (!(expr)) {                                                  \
            printf("AEMU_WH_FAILED line %d (%s), errno %d\n", __LINE__, \
                   #expr, errno);                                       \
            return -1;                                                  \
        }                                                               \
    } while (0)

enum { WINDOW = 1 << 20,
       CORE_X = 1,
       CORE_Y = 1 };

struct endpoint {
    int fd;
    char sysfs[64];
    uint64_t bar0, bar2;
};

struct window {
    uint32_t id;
    volatile uint32_t* mmio;
};

static int probe(struct endpoint* dev) {
    struct tenstorrent_get_device_info info = {.in.output_size_bytes = sizeof(info.out)};
    struct tenstorrent_get_driver_info driver = {.in.output_size_bytes = sizeof(driver.out)};
    struct {
        struct tenstorrent_query_mappings query;
        struct tenstorrent_mapping maps[6];
    } mappings = {.query.in.output_mapping_count = 6};

    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_GET_DEVICE_INFO, &info));
    CHECK(info.out.vendor_id == 0x1e52 && info.out.device_id == 0x401e);
    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_GET_DRIVER_INFO, &driver));
    CHECK(driver.out.driver_version == TENSTORRENT_DRIVER_VERSION);
    unsigned bdf = info.out.bus_dev_fn;
    snprintf(dev->sysfs, sizeof(dev->sysfs), "/sys/bus/pci/devices/%04x:%02x:%02x.%x",
             info.out.pci_domain, bdf >> 8, (bdf >> 3) & 31, bdf & 7);
    printf("tt-kmd %u.%u.%u device %04x:%04x\n", driver.out.driver_version_major,
           driver.out.driver_version_minor, driver.out.driver_version_patch,
           info.out.vendor_id, info.out.device_id);

    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_QUERY_MAPPINGS, &mappings));
    unsigned found = 0;
    for (unsigned i = 0; i < 6; i++) {
        const struct tenstorrent_mapping* map = &mappings.maps[i];
        switch (map->mapping_id) {
        case TENSTORRENT_MAPPING_RESOURCE0_UC:
            CHECK(map->mapping_size == 512 * WINDOW);
            dev->bar0 = map->mapping_base;
            found |= 1;
            break;
        case TENSTORRENT_MAPPING_RESOURCE1_UC:
            CHECK(map->mapping_size == WINDOW);
            dev->bar2 = map->mapping_base;
            found |= 2;
            break;
        case TENSTORRENT_MAPPING_RESOURCE2_UC:
            CHECK(map->mapping_size == 32 * WINDOW);
            found |= 4;
            break;
        }
    }
    CHECK(found == 7);
    puts("AEMU_WH_PROBE_OK");
    return 0;
}

static int open_device(struct endpoint* dev) {
    CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
    CHECK(!mkdir("/sys", 0755));
    CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
    int module = open("/tenstorrent.ko", O_RDONLY);
    CHECK(module >= 0);
    CHECK(!syscall(__NR_finit_module, module, "", 0));
    CHECK(!close(module));
    dev->fd = open("/dev/tenstorrent/0", O_RDWR);
    CHECK(dev->fd >= 0);
    return probe(dev);
}

static int run_test(int (*test)(const struct endpoint*)) {
    struct endpoint dev;
    if (!open_device(&dev)) {
        int status = test(&dev);
        if (!close(dev.fd) && !status) {
            puts("AEMU_INIT_OK");
        }
    }
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}

static int map_window(const struct endpoint* dev, struct window* window,
                      unsigned x, unsigned y, uint64_t address) {
    struct tenstorrent_allocate_tlb alloc = {.in.size = WINDOW};

    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &alloc));
    window->id = alloc.out.id;
    CHECK(window->id < 156); /* First 156 BAR0 windows are 1 MiB each. */
#ifdef __i386__
    /* tt-kmd v2.13.1-pre uses 1UL << 36 in CONFIGURE_TLB. Program the
     * driver-allocated window through its BAR0 registers on 32-bit x86. */
    volatile uint32_t* tlb = mmap(NULL, WINDOW, PROT_READ | PROT_WRITE, MAP_SHARED,
                                  dev->fd, dev->bar0 + 0x1fc00000);
    CHECK(tlb != MAP_FAILED);
    tlb[window->id * 2] = (address >> 20) | (x << 16) | (y << 22);
    tlb[window->id * 2 + 1] = 0;
    CHECK(!munmap((void*)tlb, WINDOW));
    uint64_t offset = dev->bar0 + window->id * WINDOW;
#else
    struct tenstorrent_configure_tlb cfg = {
        .in.id = window->id,
        .in.config = {.addr = address, .x_end = x, .y_end = y},
    };
    CHECK(!ioctl(dev->fd, TENSTORRENT_IOCTL_CONFIGURE_TLB, &cfg));
    uint64_t offset = alloc.out.mmap_offset_uc;
#endif
    window->mmio = mmap(NULL, WINDOW, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd, offset);
    CHECK(window->mmio != MAP_FAILED);
    return 0;
}

static int unmap_window(int fd, struct window* window) {
    struct tenstorrent_free_tlb release = {.in.id = window->id};
    CHECK(!munmap((void*)window->mmio, WINDOW));
    CHECK(!ioctl(fd, TENSTORRENT_IOCTL_FREE_TLB, &release));
    return 0;
}

#endif
