#if defined(__aarch64__)
#define PCI_ECAM 0x0f000000u
#define PCI_MSI 0x08020040u
#elif defined(__riscv)
#define PCI_ECAM 0x30000000u
#define PCI_MSI 0x24000000u
#elif defined(__loongarch__)
#define PCI_ECAM 0x30000000u
#define PCI_MSI 0x2ff00000u
#else
#define PCI_ECAM 0xf0000000u
#define PCI_MSI 0xfee00000u
#endif

/* These accelerators expose 32-bit registers and 64-bit prefetchable
 * apertures. The i386 guest runs without PAE and uses the low window. */
static uintptr_t pci_bar(uintptr_t cfg, unsigned index, unsigned size, bool wide) {
    unsigned off = 0x10 + 4 * index;
    uint32_t lo = read32(cfg, off);
    CHECK((lo & 15) == (wide ? 12 : 0));
    uint64_t base = lo & ~15u;
    if (wide) {
        base |= (uint64_t)read32(cfg, off + 4) << 32;
    }
    CHECK(base && !(base & (size - 1)));
    CHECK((base > UINT32_MAX) == (wide && sizeof(uintptr_t) == 8));
#ifdef __x86_64__
    map_mmio(base);
#endif
    return base;
}

/* Vector 81 is bit 17 of the pending bank starting at vector 64. */
static bool msi_pending(void) {
#if defined(__aarch64__)
    uint32_t bank = read32(0x08000000, 0x208); /* GICD_ISPENDR2 */
#elif defined(__riscv)
    uintptr_t bank;
    __asm__ volatile("csrw 0x350, %1; csrr %0, 0x351" : "=r"(bank) : "r"(0x82)); /* IMSIC EIP2 */
#elif defined(__loongarch__)
    uintptr_t bank;
    __asm__ volatile("iocsrrd.w %0, %1" : "=r"(bank) : "r"(0x1708)); /* EIOINTC ISR */
#else
    uint32_t bank = read32(PCI_MSI, 0x220); /* Local APIC IRR */
#endif
    return bank & (1u << 17);
}

static unsigned find_cap(uintptr_t cfg, unsigned id) {
    unsigned cap = read32(cfg, 0x34) & 255;
    for (unsigned i = 0; (read32(cfg, cap) & 255) != id; i++) {
        CHECK(cap && i < 48);
        cap = (read32(cfg, cap) >> 8) & 255;
    }
    return cap;
}

static void pci_power(uintptr_t cfg, unsigned state) {
    unsigned pmcsr = find_cap(cfg, 1) + 4;
    write32(cfg, pmcsr, state);
    CHECK((read32(cfg, pmcsr) & 0xb) == (8 | state)); /* No_Soft_Reset */
}

/* Like a driver performing FLR, restore the assigned addresses before
 * allowing the function to decode memory or start DMA again. */
static void pci_flr(uintptr_t cfg) {
    uint32_t bars[6];
    for (unsigned i = 0; i < 6; i++) {
        bars[i] = read32(cfg, 0x10 + 4 * i);
    }
    unsigned pcie = find_cap(cfg, 0x10);
    CHECK(read32(cfg, pcie + 4) & (1u << 28));
    write32(cfg, pcie + 8, 1u << 15);
    CHECK(!(read32(cfg, pcie + 8) & (1u << 15)));
    CHECK(!(read32(cfg, 4) & 6));
    bool upper = false;
    for (unsigned i = 0; i < 6; i++) {
        /* Low words retain the type flags. A 64-bit BAR's upper
         * word contains only address bits, so FLR clears it all. */
        CHECK(read32(cfg, 0x10 + 4 * i) == (upper ? 0 : bars[i] & 15));
        upper = !upper && (bars[i] & 6) == 4;
        write32(cfg, 0x10 + 4 * i, bars[i]);
    }
    write32(cfg, 4, 6);
}

static void enable_msi_receiver(void) {
#if defined(__i386__) || defined(__x86_64__)
    write32(PCI_MSI, 0xf0, 0x1ff); /* Enable local APIC. */
#endif
}

/* Use one message and a shared pending-bit check on every board. */
static inline unsigned pci_enable_msi(uintptr_t cfg) {
    unsigned cap = find_cap(cfg, 5);
    uint32_t control = read32(cfg, cap);
    CHECK(control & (1 << 23)); /* 64-bit MSI address */
    write64(cfg, cap + 4, PCI_MSI);
    write32(cfg, cap + 12, 81);
    write32(cfg, cap, control | (1 << 16));
    enable_msi_receiver();
    CHECK(!msi_pending());
    return cap;
}
