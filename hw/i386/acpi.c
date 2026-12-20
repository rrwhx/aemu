/* ACPI tables for both Linux PC boot modes. */
#include "qemu/osdep.h"
#include "hw/intc/apic.h"
#include "pc.h"

enum {
    RSDP = 0xe0000,
    RSDT = 0xe0040,
    FADT = 0xe0080,
    FACS = 0xe0100,
    DSDT = 0xe0140,
    MADT = 0xe1000,
    MCFG = 0xe1080,
};

static void st32(uint8_t* p, uint32_t value) {
    for (unsigned i = 0; i < 4; i++) {
        p[i] = value >> (8 * i);
    }
}

static void acpi_checksum(uint8_t* p, unsigned size, unsigned offset) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < size; i++) {
        sum += p[i];
    }
    p[offset] -= sum;
}

static void acpi_header(uint8_t* p, const char sig[4], unsigned size) {
    memcpy(p, sig, 4);
    st32(p + 4, size);
    p[8] = 1;
    memcpy(p + 10, "AEMU  ", 6);
    memcpy(p + 16, "AEMUISA ", 8);
    st32(p + 24, 1);
    memcpy(p + 28, "AEMU", 4);
    st32(p + 32, 1);
    acpi_checksum(p, size, 9);
}

#define AML_U32(value) (uint8_t)(value), (uint8_t)((value) >> 8), \
                       (uint8_t)((value) >> 16), (uint8_t)((value) >> 24)
#define AML_U64(value) AML_U32(value), AML_U32((uint64_t)(value) >> 32)

static size_t acpi_platform_device(uint8_t* p, unsigned slot, DeviceKind kind, IoResource res) {
    const char* hid = device_models[kind].hid;
    /* Scope (\_SB) { Device (...) { Name (_HID, device ID)
     *   Name (_UID, slot)
     *   Name (_CRS, ResourceTemplate () {
     *     Memory32Fixed (ReadWrite, res.base, res.size)
     *     Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) { res.irq }
     *   })
     * } }
     */
    const uint8_t aml[] = {
        0x10,
        0x44,
        0x04,
        0x5c,
        '_',
        'S',
        'B',
        '_',
        0x5b,
        0x82,
        0x3b,
        device_is_accelerator(kind) ? 'A' : 'V',
        'I',
        'O',
        '0' + slot,
        0x08,
        '_',
        'H',
        'I',
        'D',
        0x0d,
        hid[0],
        hid[1],
        hid[2],
        hid[3],
        hid[4],
        hid[5],
        hid[6],
        hid[7],
        0,
        0x08,
        '_',
        'U',
        'I',
        'D',
        0x0a,
        slot,
        0x08,
        '_',
        'C',
        'R',
        'S',
        0x11,
        0x1a,
        0x0a,
        0x17,
        0x86,
        9,
        0,
        1,
        AML_U32(res.base),
        AML_U32(res.size),
        0x89,
        6,
        0,
        3,
        1,
        AML_U32(res.irq),
        0x79,
        0,
    };
    memcpy(p, aml, sizeof(aml));
    return sizeof(aml);
}

/* AML PkgLength includes its own bytes. Use two bytes even when the
 * specific package would fit a one-byte length. */
static void aml_length(uint8_t* field, const uint8_t* end) {
    size_t size = end - field;
    assert(size < 4096);
    field[0] = 0x40 | (size & 15);
    field[1] = size >> 4;
}

/* Describe the fixed ISA UART so the 8250 PnP driver can use its IRQ
 * directly. Legacy IRQ probing transmits 0xff on the console. */
static size_t acpi_com1(uint8_t* p) {
    const unsigned base = pc_com1.base;
    const unsigned mask = 1u << pc_com1.irq;
    const uint8_t aml[] = {
        0x10,
        0,
        0,
        0x5c,
        '_',
        'S',
        'B',
        '_',
        0x5b,
        0x82,
        0,
        0,
        'C',
        'O',
        'M',
        '1',
        0x08,
        '_',
        'H',
        'I',
        'D',
        0x0d,
        'P',
        'N',
        'P',
        '0',
        '5',
        '0',
        '1',
        0,
        0x08,
        '_',
        'U',
        'I',
        'D',
        1,
        0x08,
        '_',
        'C',
        'R',
        'S',
        0x11,
        16,
        0x0a,
        13,
        /* IO (Decode16, base, base, 1, size), IRQNoFlags () { irq } */
        0x47,
        1,
        base,
        base >> 8,
        base,
        base >> 8,
        1,
        pc_com1.size,
        0x22,
        mask,
        mask >> 8,
        0x79,
        0,
    };
    memcpy(p, aml, sizeof(aml));
    aml_length(p + 10, p + sizeof(aml));
    aml_length(p + 1, p + sizeof(aml));
    return sizeof(aml);
}

static size_t acpi_pci_root(uint8_t* p, const MachineLayout* layout) {
    unsigned slots = layout->pci_count;
    const PCILayout* pci = &layout->pci;
    PCIWindow high_mmio = pci->high_mmio;
    /* Scope (\_SB) { Device (PCI0) { ... } Device (RES0) { ... } }
     * Bus zero and the MMIO windows are producer resources. The MCFG
     * range is reserved separately, outside PCI0's allocatable space. */
    static const uint8_t root[] = {
        0x10,
        0,
        0,
        0x5c,
        '_',
        'S',
        'B',
        '_',
        0x5b,
        0x82,
        0,
        0,
        'P',
        'C',
        'I',
        '0',
        0x08,
        '_',
        'H',
        'I',
        'D',
        0x0d,
        'P',
        'N',
        'P',
        '0',
        'A',
        '0',
        '8',
        0,
        0x08,
        '_',
        'C',
        'I',
        'D',
        0x0d,
        'P',
        'N',
        'P',
        '0',
        'A',
        '0',
        '3',
        0,
        0x08,
        '_',
        'U',
        'I',
        'D',
        0,
        0x08,
        '_',
        'S',
        'E',
        'G',
        0,
        0x08,
        '_',
        'B',
        'B',
        'N',
        0,
        0x08,
        '_',
        'C',
        'R',
        'S',
        0x11,
    };
    const uint8_t resources[] = {
        0x88,
        13,
        0,
        2,
        0x0c,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        1,
        0,
        0x87,
        23,
        0,
        0,
        0x0c,
        1,
        AML_U32(0),
        AML_U32(pci->mmio.base),
        AML_U32(pci->mmio.base + pci->mmio.size - 1),
        AML_U32(0),
        AML_U32(pci->mmio.size),
    };
    static const uint8_t methods[] = {
        /* Method (_OSC, 4, Serialized). Only the PCIe capability
         * registers pass to the OS. No hotplug, PME, LTR or AER ports. */
        0x14,
        0x43,
        7,
        '_',
        'O',
        'S',
        'C',
        0x0c,
        0x8a,
        0x6b,
        0,
        'C',
        'D',
        'W',
        '1', /* CreateDWordField (Arg3, 0, CDW1) */
        /* If Arg0 != ToUUID ("33DB4D5B-1FF7-401C-9657-7441C03DD766") */
        0xa0,
        0x23,
        0x92,
        0x93,
        0x68,
        0x11,
        0x13,
        0x0a,
        16,
        0x5b,
        0x4d,
        0xdb,
        0x33,
        0xf7,
        0x1f,
        0x1c,
        0x40,
        0x96,
        0x57,
        0x74,
        0x41,
        0xc0,
        0x3d,
        0xd7,
        0x66,
        0x7d,
        'C',
        'D',
        'W',
        '1',
        0x0a,
        4,
        'C',
        'D',
        'W',
        '1', /* Unknown UUID */
        0xa1,
        0x3e,
        0xa0,
        0x10,
        0x92,
        0x93,
        0x69,
        1, /* ElseIf Arg1 != 1 */
        0x7d,
        'C',
        'D',
        'W',
        '1',
        0x0a,
        8,
        'C',
        'D',
        'W',
        '1', /* Unknown revision */
        0xa1,
        0x2b,
        0x8a,
        0x6b,
        0x0a,
        8,
        'C',
        'D',
        'W',
        '3', /* Else CDW3 at byte 8 */
        0x7b,
        'C',
        'D',
        'W',
        '3',
        0x0a,
        0x10,
        0x60, /* Local0 = CDW3 & 0x10 */
        0xa0,
        0x19,
        0x92,
        0x93,
        0x60,
        'C',
        'D',
        'W',
        '3', /* If Local0 != CDW3 */
        0x7d,
        'C',
        'D',
        'W',
        '1',
        0x0a,
        0x10,
        'C',
        'D',
        'W',
        '1', /* Capabilities masked */
        0x70,
        0x60,
        'C',
        'D',
        'W',
        '3', /* CDW3 = Local0 */
        0xa4,
        0x6b, /* Return (Arg3) */

        0x08,
        '_',
        'P',
        'R',
        'T',
        0x12,
        0,
        0,
    };
    const uint8_t reserve[] = {
        0x5b,
        0x82,
        0,
        0,
        'R',
        'E',
        'S',
        '0',
        0x08,
        '_',
        'H',
        'I',
        'D',
        0x0d,
        'P',
        'N',
        'P',
        '0',
        'C',
        '0',
        '2',
        0,
        0x08,
        '_',
        'C',
        'R',
        'S',
        0x11,
        17,
        0x0a,
        14,
        0x86,
        9,
        0,
        1,
        AML_U32(pci->ecam),
        AML_U32(PCI_ECAM_SIZE),
        0x79,
        0,
    };
    memcpy(p, root, sizeof(root));
    /* Buffer (ByteConst) containing the fixed ranges and optionally a
     * prefetchable, read-write QWordMemory range above 4 GiB. */
    uint8_t* crs = p + sizeof(root);
    uint8_t* q = crs + 4;
    memcpy(q, resources, sizeof(resources));
    q += sizeof(resources);
    if (high_mmio.size) {
        const uint8_t high[] = {
            0x8a,
            43,
            0,
            0,
            0x0c,
            7,
            AML_U64(0),
            AML_U64(high_mmio.base),
            AML_U64(high_mmio.base + high_mmio.size - 1),
            AML_U64(0),
            AML_U64(high_mmio.size),
        };
        memcpy(q, high, sizeof(high));
        q += sizeof(high);
    }
    *q++ = 0x79; /* EndTag */
    *q++ = 0;
    aml_length(crs, q);
    crs[2] = 0x0a;
    crs[3] = q - (crs + 4);
    memcpy(q, methods, sizeof(methods));
    q += sizeof(methods);
    uint8_t* prt = q - 2;
    *q++ = slots * 4;
    for (unsigned slot = 1; slot <= slots; slot++) {
        for (unsigned pin = 0; pin < 4; pin++) {
            /* Wildcard function, zero-based pin, direct GSI. */
            uint8_t route[] = {
                0x12,
                12,
                4,
                0x0c,
                AML_U32((slot << 16) | 0xffff),
                0x0a,
                pin,
                0,
                0x0a,
                pci->irq_base + ((slot + pin) & 3),
            };
            memcpy(q, route, sizeof(route));
            q += sizeof(route);
        }
    }
    aml_length(prt, q);
    aml_length(p + 10, q);
    memcpy(q, reserve, sizeof(reserve));
    aml_length(q + 2, q + sizeof(reserve));
    q += sizeof(reserve);
    aml_length(p + 1, q);
    return q - p;
}

static void acpi_pci_tables(MachineState* machine) {
    /* One local APIC and one I/O APIC. ISA IRQ0 uses GSI 2. */
    const uint8_t topology[] = {
        AML_U32(LAPIC_BASE),
        AML_U32(1), /* Dual 8259 present. */
        0,
        8,
        0,
        0,
        AML_U32(1),
        1,
        12,
        1,
        0,
        AML_U32(IOAPIC_BASE),
        AML_U32(0),
        2,
        10,
        0,
        0,
        AML_U32(2),
        0,
        0,
    };
    uint8_t* p = machine_ram_ptr(machine, MADT, 36 + sizeof(topology));
    memcpy(p + 36, topology, sizeof(topology));
    acpi_header(p, "APIC", 36 + sizeof(topology));

    /* One entry covering segment 0, bus 0. */
    p = machine_ram_ptr(machine, MCFG, 60);
    st32(p + 44, machine->layout.pci.ecam);
    acpi_header(p, "MCFG", 60);
}

bool pc_acpi_init(MachineState* machine, const DeviceOptions* opts) {
    const MachineLayout* layout = &machine->layout;
    /* Name (_S5_, Package (2) { 5, 5 }) */
    static const uint8_t s5[] = {
        0x08, '_', 'S', '5', '_', 0x12, 6, 2, 0x0a, 5, 0x0a, 5};
    uint8_t* p = machine_ram_ptr(machine, DSDT, MADT - DSDT);
    unsigned size = 36 + sizeof(s5);
    memcpy(p + 36, s5, sizeof(s5));
    size += acpi_com1(p + size);
    for (unsigned slot = 0; slot < layout->slot_count; slot++) {
        size += acpi_platform_device(p + size, slot, opts->mmio[slot].kind, layout->slots[slot]);
    }
    if (layout->pci_count) {
        size += acpi_pci_root(p + size, layout);
        acpi_pci_tables(machine);
    }
    assert(size <= MADT - DSDT);
    acpi_header(p, "DSDT", size);

    p = machine_ram_ptr(machine, FACS, 64);
    memcpy(p, "FACS", 4);
    st32(p + 4, 64);

    p = machine_ram_ptr(machine, FADT, 116);
    st32(p + 36, FACS);
    st32(p + 40, DSDT);
    p[46] = 9; /* SCI interrupt */
    st32(p + 56, PM_EVENT);
    st32(p + 64, PM_CONTROL);
    st32(p + 76, PM_TIMER);
    p[88] = 4;        /* event status and enable */
    p[89] = 2;        /* PM1a control */
    p[91] = 4;        /* timer register size */
    st32(p + 112, 1); /* WBINVD supported */
    acpi_header(p, "FACP", 116);

    p = machine_ram_ptr(machine, RSDT, 48);
    st32(p + 36, FADT);
    if (layout->pci_count) {
        st32(p + 40, MADT);
        st32(p + 44, MCFG);
    }
    acpi_header(p, "RSDT", layout->pci_count ? 48 : 40);
    p = machine_ram_ptr(machine, RSDP, 20);
    memcpy(p, "RSD PTR ", 8);
    memcpy(p + 9, "AEMU  ", 6);
    st32(p + 16, RSDT);
    acpi_checksum(p, 20, 8);
    return true;
}

#undef AML_U64
#undef AML_U32
