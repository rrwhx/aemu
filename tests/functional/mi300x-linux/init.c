/* A small Linux PCI client for a linked gfx942 HSA code object. Run with
 * the PCI function unbound. No host-side kernel extraction or patching. */
#include <nolibc.h>
#include <linux/elf.h>
#include <linux/pci_regs.h>
#include <linux/reboot.h>
#include "aemu/accelerator.h"
#include "aemu/mi300x.h"
#include "gemm.h"
#include "hsaco.h"

#define CHECK(expr)                                                     \
    do {                                                                \
        if (!(expr)) {                                                  \
            printf("AEMU_MI_FAILED line %d (%s), errno %d\n", __LINE__, \
                   #expr, errno);                                       \
            return -1;                                                  \
        }                                                               \
    } while (0)

/* The test runner puts the MI300X in the first PCI slot. */
#define DEVICE "/sys/bus/pci/devices/0000:00:01.0/"
#define GPU(addr) (AEMU_MI_VRAM_BASE + (addr))

enum {
    RING = 0,
    RPTR = 0x1000,
    SIGNAL = 0x1040,
    ARGS = 0x1100,
    A = 0x2000,
    B = 0x3000,
    OUT = 0x4000,
    IMAGE = 0x10000,
};

enum { GEMM,
       MFMA,
       COUNT };
static struct HsacoSymbol symbols[COUNT] = {
    [GEMM] = {.name = "gemm.kd"},
    [MFMA] = {.name = "mfma.kd"},
};
static const struct Kernel {
    unsigned rows, cols, k, groups;
} kernels[COUNT] = {
    [GEMM] = {GEMM_ROWS, GEMM_COLS, GEMM_K, GEMM_ROWS},
    [MFMA] = {16, 16, 4, 1},
};

static volatile uint32_t *bar, *mmio, *doorbells;
static _Alignas(8) uint8_t image[HSACO_SIZE];

static void* map_bar(const char* path, unsigned length) {
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        return MAP_FAILED;
    }
    void* p = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p;
}

static int check_rom(void) {
    int fd = open(DEVICE "rom", O_RDWR);
    CHECK(fd >= 0 && write(fd, "1\n", 2) == 2);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    uint8_t rom[4096];
    CHECK(read(fd, rom, sizeof(rom)) == sizeof(rom));
    CHECK(!lseek(fd, 0, SEEK_SET) && write(fd, "0\n", 2) == 2);
    CHECK(!close(fd));
    uint8_t sum = 0;
    for (unsigned i = 0; i < sizeof(rom); i++) {
        sum += rom[i];
    }
    CHECK(!sum && rom[0] == 0x55 && rom[1] == 0xaa && rom[2] * 512 == sizeof(rom));
    unsigned pcir = rom[0x18] | (rom[0x19] << 8);
    unsigned atom = rom[0x48] | (rom[0x49] << 8);
    CHECK(pcir <= sizeof(rom) - 24 && !memcmp(rom + pcir, "PCIR", 4));
    uint32_t id;
    memcpy(&id, rom + pcir + 4, 4);
    CHECK(id == AEMU_MI300X_ID);
    CHECK(atom <= sizeof(rom) - 8 && !memcmp(rom + atom + 4, "ATOM", 4));
    return 0;
}

static int write_attribute(const char* path, const char* value) {
    int fd = open(path, O_WRONLY);
    CHECK(fd >= 0);
    size_t size = strlen(value);
    CHECK(write(fd, value, size) == (ssize_t)size);
    CHECK(!close(fd));
    return 0;
}

static int set_power(int fd, unsigned pmcsr, uint8_t state) {
    uint8_t status;
    CHECK(lseek(fd, pmcsr, SEEK_SET) == pmcsr && write(fd, &state, 1) == 1);
    CHECK(lseek(fd, pmcsr, SEEK_SET) == pmcsr && read(fd, &status, 1) == 1);
    CHECK((status & (PCI_PM_CTRL_STATE_MASK | PCI_PM_CTRL_NO_SOFT_RESET)) ==
          (state | PCI_PM_CTRL_NO_SOFT_RESET));
    return 0;
}

static int check_pci_lifecycle(int fd, const uint32_t* config) {
    const uint8_t* bytes = (const uint8_t*)config;
    const uint32_t* dsn = config + PCI_CFG_SPACE_SIZE / 4;
    CHECK(PCI_EXT_CAP_ID(dsn[0]) == PCI_EXT_CAP_ID_DSN && PCI_EXT_CAP_VER(dsn[0]) == 1);
    CHECK(dsn[1] || dsn[2]);

    unsigned pm = bytes[PCI_CAPABILITY_LIST];
    for (unsigned n = 0;; n++) {
        CHECK(n < 48 && pm >= PCI_STD_HEADER_SIZEOF && !(pm & 3));
        if (bytes[pm + PCI_CAP_LIST_ID] == PCI_CAP_ID_PM) {
            break;
        }
        pm = bytes[pm + PCI_CAP_LIST_NEXT];
    }
    CHECK(pm + PCI_PM_SIZEOF <= PCI_CFG_SPACE_SIZE);

    /* D3hot stops BAR decoding. No_Soft_Reset preserves the selected bank. */
    volatile uint32_t* bank = mmio + AEMU_MI_VRAM_PAGE / 4;
    *bank = 1;
    CHECK(*bank == 1);
    CHECK(!set_power(fd, pm + PCI_PM_CTRL, 3));
    CHECK(*bank == UINT32_MAX);
    *bank = 2;
    CHECK(!set_power(fd, pm + PCI_PM_CTRL, 0));
    CHECK(*bank == 1);

    /* Linux saves and restores PCI resources around FLR. The bank
     * selector belongs to the endpoint and must return to its default. */
    CHECK(!write_attribute(DEVICE "reset_method", "flr"));
    CHECK(!write_attribute(DEVICE "reset", "1"));
    uint8_t restored[PCI_CFG_SPACE_SIZE + PCI_EXT_CAP_DSN_SIZEOF];
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(read(fd, restored, sizeof(restored)) == sizeof(restored));
    unsigned enabled = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    CHECK((restored[PCI_COMMAND] & enabled) == enabled);
    CHECK(!memcmp(restored + PCI_BASE_ADDRESS_0, bytes + PCI_BASE_ADDRESS_0, PCI_STD_NUM_BARS * 4));
    CHECK(!memcmp(restored + PCI_CFG_SPACE_SIZE, dsn, PCI_EXT_CAP_DSN_SIZEOF));
    CHECK(*bank == 0);
    puts("AEMU_MI_PCI_LIFE_OK");
    return 0;
}

static int connect_gpu(void) {
    uint32_t config[PCI_CFG_SPACE_EXP_SIZE / 4];
    CHECK(!mkdir("/sys", 0755));
    CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
    CHECK(access(DEVICE "driver", F_OK) != 0 && errno == ENOENT);
    int fd = open(DEVICE "config", O_RDWR);
    CHECK(fd >= 0);
    CHECK(read(fd, config, sizeof(config)) == sizeof(config));
    CHECK(config[0] == AEMU_MI300X_ID);
    /* Check the addresses after Linux has had a chance to reassign BARs.
     * The 32-bit test kernel has no PAE and uses the low window. */
    if (sizeof(uintptr_t) == 8) {
        CHECK(config[PCI_BASE_ADDRESS_1 / 4] && config[PCI_BASE_ADDRESS_3 / 4]);
    }
    uint16_t cmd = config[PCI_COMMAND / 4];
    cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    CHECK(lseek(fd, PCI_COMMAND, SEEK_SET) == PCI_COMMAND);
    CHECK(write(fd, &cmd, 2) == 2);

    CHECK(!check_rom());
    bar = map_bar(DEVICE "resource0", IMAGE + HSACO_SIZE);
    doorbells = map_bar(DEVICE "resource2", 4096);
    mmio = map_bar(DEVICE "resource5", AEMU_MI_BAR5_SIZE);
    CHECK(bar != MAP_FAILED && doorbells != MAP_FAILED && mmio != MAP_FAILED);
    CHECK(mmio[AEMU_MI_VRAM_MIB / 4] == (AEMU_MI_VRAM_SIZE >> 20));
    CHECK(!check_pci_lifecycle(fd, config));
    CHECK(!close(fd));
    puts("AEMU_MI_PCI_OK");
    return 0;
}

static int load_kernels(void) {
    int end = hsaco_load(image, GPU(IMAGE), symbols, COUNT);
    CHECK(end > 0);
    for (int i = 0; i < end; i += 4) {
        uint32_t word;
        memcpy(&word, image + i, 4);
        bar[(IMAGE + i) / 4] = word;
    }
    puts("AEMU_MI_HSACO_OK");
    return 0;
}

static uint32_t bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static void publish(unsigned index) {
    const struct Kernel* k = kernels + index;
    unsigned args = ARGS + index * 0x400;
    unsigned out = OUT + index * 0x1000;
    volatile uint32_t* packet = bar + (RING + AQL_PACKET_SIZE * index) / 4;
    for (unsigned i = 0; i < k->rows * k->cols; ++i) {
        bar[out / 4 + i] = 0xdeadbeef;
    }
    put64(bar, args, GPU(out));
    put64(bar, args + 8, GPU(A));
    put64(bar, args + 16, GPU(B));
    bar[(args + 24) / 4] = k->k;

    hsaco_dispatch(packet, image, GPU(IMAGE), symbols[index].offset,
                   GPU(args), GPU(SIGNAL), k->groups);
}

static int test(void) {
    CHECK(!connect_gpu() && !load_kernels());
    for (unsigned i = 0; i < GEMM_ROWS * GEMM_K; ++i) {
        bar[A / 4 + i] = bits(gemm_a(i));
    }
    for (unsigned i = 0; i < GEMM_K * GEMM_COLS; ++i) {
        bar[B / 4 + i] = bits(gemm_b(i));
    }
    put64(bar, SIGNAL, 1); /* AMD_SIGNAL_KIND_USER */
    put64(bar, SIGNAL + 8, COUNT);
    put64(bar, SIGNAL + 16, 0);
    put64(bar, RPTR, 0);
    for (unsigned i = 0; i < COUNT; i++) {
        publish(i);
    }
    mmio[AEMU_MI_GRBM_GFX_CNTL / 4] = 4;
    mmio[AEMU_MI_CP_HQD_VMID / 4] = 0;
    put64(mmio, AEMU_MI_CP_HQD_PQ_BASE, GPU(RING) >> 8);
    mmio[AEMU_MI_CP_HQD_PQ_CONTROL / 4] = 9;
    put64(mmio, AEMU_MI_CP_HQD_RPTR_REPORT, GPU(RPTR));
    mmio[AEMU_MI_CP_HQD_DOORBELL_CONTROL / 4] = AEMU_MI_CP_DOORBELL_ENABLE;
    mmio[AEMU_MI_CP_HQD_AQL_CONTROL / 4] = 1;
    mmio[AEMU_MI_CP_HQD_ACTIVE / 4] = 1;
    __sync_synchronize();
    doorbells[1] = 0;
    doorbells[0] = COUNT - 1;
    volatile uint32_t* status = mmio + AEMU_MI_DIAGNOSTIC / 4;
    for (unsigned i = 0; bar[RPTR / 4] != COUNT; i++) {
        if (i == 1000000 || (status[AEMU_ACCEL_STATUS / 4] & AEMU_ACCEL_FAULT)) {
            printf("dispatch status=%x error=%x detail=%x pc=%x\n",
                   status[AEMU_ACCEL_STATUS / 4], status[AEMU_ACCEL_ERROR / 4],
                   status[AEMU_ACCEL_DETAIL / 4], status[AEMU_MI_PC_LO / 4]);
            return -1;
        }
    }
    __sync_synchronize();
    CHECK(bar[SIGNAL / 4 + 2] == 0 && bar[SIGNAL / 4 + 3] == 0);
    for (unsigned index = 0; index < COUNT; index++) {
        const struct Kernel* k = kernels + index;
        unsigned base = (OUT + index * 0x1000) / 4;
        for (unsigned row = 0; row < k->rows; row++) {
            for (unsigned col = 0; col < k->cols; col++) {
                int expected = gemm_expected(row, col, k->cols, k->k);
                CHECK(bar[base + row * k->cols + col] == bits(expected));
            }
        }
    }
    puts("AEMU_MI_GEMM_OK");
    puts("AEMU_MI_MFMA_OK");
    return 0;
}

int main(void) {
    if (!test()) {
        puts("AEMU_INIT_OK");
    }
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}
