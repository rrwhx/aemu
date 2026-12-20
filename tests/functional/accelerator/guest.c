/* All guests run the same workload with interrupts masked. Inspect the
 * controller's pending bits to verify the board actually wired each IRQ. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "aemu/accelerator.h"
#include "aemu/wormhole.h"

#if defined(__aarch64__)
#define PLATFORM_BASE 0x0a000000u
#elif defined(__riscv)
#define PLATFORM_BASE 0x10001000u
#elif defined(__loongarch__)
#define PLATFORM_BASE 0x1f000000u
#else
#define PLATFORM_BASE 0xfeb00000u
#endif
#define MI300X PLATFORM_BASE
#define WORMHOLE (PLATFORM_BASE + 0x1000)
#define ETHOS (PLATFORM_BASE + 0x2000)
#define PEER (PLATFORM_BASE + 0x3000)

_Noreturn void poweroff(void);

static void print(const char* s) {
    while (*s) {
#if defined(__aarch64__)
        *(volatile uint32_t*)0x09000000 = *s++;
#elif defined(__riscv)
        *(volatile uint8_t*)0x10000000 = *s++;
#elif defined(__loongarch__)
        *(volatile uint8_t*)0x1fe001e0 = *s++;
#else
        __asm__ volatile("outb %0, %w1" ::"a"(*s++), "d"(0x3f8));
#endif
    }
}

#define STR_(s) #s
#define STR(s) STR_(s)
#define CHECK(expr)                                            \
    do {                                                       \
        if (!(expr)) {                                         \
            print(__FILE__ ":" STR(__LINE__) ": " #expr "\n"); \
            poweroff();                                        \
        }                                                      \
    } while (0)

#ifdef __x86_64__
/* The boot loader identity maps low RAM only. Extend the map with 2 MiB
 * pages for the fourth GiB and each GiB containing a high PCI BAR. */
static void map_mmio(uintptr_t base) {
    static _Alignas(4096) uint64_t pd[5][512]; /* One low, up to two BARs per card. */
    static unsigned used;
    uintptr_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    uint64_t* pdpt = (uint64_t*)(*(uint64_t*)cr3 & ~0xfffull);
    uintptr_t index = base >> 30;
    CHECK(index < 512);
    if (pdpt[index] & 1) {
        return;
    }
    CHECK(used < sizeof(pd) / sizeof(pd[0]));
    uint64_t* page = pd[used++];
    for (unsigned i = 0; i < 512; ++i) {
        page[i] = (index << 30) | (i << 21) | 0x83;
    }
    pdpt[index] = (uintptr_t)page | 3;
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
}
#endif

static uint32_t read32(uintptr_t base, unsigned offset) {
    uint32_t value = *(volatile uint32_t*)(base + offset);
    __asm__ volatile("" ::: "memory");
    return value;
}

static void write32(uintptr_t base, unsigned offset, uint32_t value) {
    __asm__ volatile("" ::: "memory");
    *(volatile uint32_t*)(base + offset) = value;
}

static void write64(uintptr_t base, unsigned offset, uint64_t value) {
    write32(base, offset, value);
    write32(base, offset + 4, value >> 32);
}

static inline unsigned wait_status(uintptr_t base) {
    unsigned status;
    for (unsigned i = 0; (status = read32(base, AEMU_ACCEL_STATUS)) == AEMU_ACCEL_BUSY; ++i) {
        CHECK(i < 1000000);
    }
    return status;
}

#ifdef TEST_PCI
#include "pci.h"
#ifdef TEST_WORMHOLE_PCI
#include "wormhole-pci.h"
#elif defined(TEST_B200_PCI)
#include "../b200/guest.h"
#elif defined(TEST_GB100_PCI)
#include "gb100-pci.h"
#else
#include "../mi300x/pci.h"
#endif
#else
static bool irq_pending(uintptr_t base) {
    unsigned slot = (base - MI300X) / 0x1000;
#if defined(__aarch64__)
    return read32(0x08000000, 0x204) & (1u << (16 + slot)); /* GICD_ISPENDR1 */
#elif defined(__riscv)
    return read32(0x0c000000, 0x1000) & (1u << (2 + slot)); /* PLIC pending */
#elif defined(__loongarch__)
    static const unsigned irq[] = {8, 9, 6, 5};
    uintptr_t estat;
    __asm__ volatile("csrrd %0, 0x5" : "=r"(estat));
    return estat & (1u << irq[slot]);
#else
    static const unsigned irq[] = {5, 6, 7, 3};
    uint8_t irr;
    __asm__ volatile("inb $0x20, %0" : "=a"(irr));
    return irr & (1u << irq[slot]);
#endif
}

static void start(uintptr_t base, uint64_t address, uint32_t count) {
    write64(base, AEMU_ACCEL_BASE_LO, address);
    write32(base, AEMU_ACCEL_COUNT, count);
    write32(base, AEMU_ACCEL_IRQ_ENABLE, 1);
    write32(base, AEMU_ACCEL_CMD, AEMU_ACCEL_START);
}

static void finish(uintptr_t base, unsigned error) {
    unsigned status = error ? AEMU_ACCEL_FAULT : AEMU_ACCEL_DONE;
    CHECK(wait_status(base) == status);
    CHECK(read32(base, AEMU_ACCEL_ERROR) == error);
    CHECK(read32(base, AEMU_ACCEL_IRQ_STATUS) == status);
    CHECK(irq_pending(base));
    write32(base, AEMU_ACCEL_CMD, AEMU_ACCEL_ACK);
    CHECK(read32(base, AEMU_ACCEL_IRQ_STATUS) == 0);
#if defined(__aarch64__) || defined(__loongarch__)
    CHECK(!irq_pending(base)); /* Level-sensitive inputs. */
#endif
}

static void submit(uintptr_t base, const void* buffer, uint32_t count) {
    start(base, (uintptr_t)buffer, count);
    finish(base, AEMU_ACCEL_OK);
    CHECK(read32(base, AEMU_ACCEL_COMPLETED) == count);
}

static void test_bridge(uintptr_t base, uint32_t id) {
    CHECK(read32(base, AEMU_ACCEL_ID) == id);
    CHECK(read32(base, AEMU_ACCEL_VERSION) == 1);
    CHECK(read32(base, AEMU_ACCEL_STATUS) == 0);
    CHECK(!irq_pending(base));
    if (id == AEMU_WORMHOLE_ID) {
        write32(base, AEMU_WH_OPERATION, AEMU_WH_CONFIG_READ);
    }
    /* Reject DMA to a neighbouring device. An error must remain pending
     * while masked and reach the controller on unmask. */
    write64(base, AEMU_ACCEL_BASE_LO, ETHOS);
    write32(base, AEMU_ACCEL_COUNT, id == AEMU_WORMHOLE_ID ? 4 : 1);
    write32(base, AEMU_ACCEL_CMD, AEMU_ACCEL_START);
    CHECK(wait_status(base) == AEMU_ACCEL_FAULT);
    CHECK(read32(base, AEMU_ACCEL_IRQ_STATUS) == AEMU_ACCEL_FAULT);
    CHECK(!irq_pending(base));
    write32(base, AEMU_ACCEL_IRQ_ENABLE, 1);
    finish(base, AEMU_ACCEL_DMA_ERROR);
    CHECK(read32(base, AEMU_ACCEL_FAULT_LO) == ETHOS);
    write32(base, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    CHECK(read32(base, AEMU_ACCEL_IRQ_ENABLE) == 0);
    CHECK(read32(base, AEMU_ACCEL_ERROR) == 0);
    CHECK(read32(base, AEMU_ACCEL_COUNT) == 0);
}

#include "mi300x.h"
#include "wormhole.h"
#include "ethos-u65.h"
#endif

void guest_main(void) {
#ifdef __x86_64__
    map_mmio(PLATFORM_BASE);
#endif
#ifdef TEST_WORMHOLE_PCI
    test_wormhole_pci();
    print("AEMU_WORMHOLE_PCI_OK\n");
#elif defined(TEST_MI300X_PCI)
    test_mi300x_pci();
    print("AEMU_MI300X_PCI_OK\n");
#elif defined(TEST_B200_PCI)
    test_b200();
    print("AEMU_B200_PCI_OK\n");
#elif defined(TEST_GB100_PCI)
    test_gb100_pci();
    print("AEMU_GB100_PCI_OK\n");
#else
    test_bridge(MI300X, AEMU_MI300X_ID);
    test_bridge(WORMHOLE, AEMU_WORMHOLE_ID);
    test_bridge(PEER, AEMU_WORMHOLE_ID);

    /* An invalid HSA packet must not consume a dispatch or prevent the
     * next valid kernel from completing after the fault is acknowledged. */
    static _Alignas(64) const uint64_t empty_packet[8];
    start(MI300X, (uintptr_t)empty_packet, 1);
    finish(MI300X, AEMU_ACCEL_BAD_COMMAND);
    CHECK(read32(MI300X, AEMU_ACCEL_COMPLETED) == 0);
    test_mi300x();
    test_wormhole();
    test_ethos_u65();
    print("AEMU_ACCEL_OK\n");
#endif
}
