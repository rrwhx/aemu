/* Linux drivers/gpu/drm/amd/include/discovery.h defines the little-endian
 * ROM table format. Publish one virtual die and a single compute complex.
 * Version IDs select the CDNA 3 register families. A discovery record does
 * not supply the firmware needed by the vendor driver to boot those IPs. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "aemu/accelerator.h"
#include "aemu/mi300x.h"
#include "discovery.h"

enum {
    HEADER_SIZE = 60,
    IP_HEADER_SIZE = 80,
    DIE_HEADER_SIZE = 4,
    SEGMENTS = 6,
    IP_SIZE = 8 + SEGMENTS * 4,
    IP_TABLE = 0,
    GC_TABLE = 1,
    HARVEST_TABLE = 2,
    VCN_HWID = 12,
};

typedef struct IPBlock {
    uint16_t id;
    uint8_t major, minor, revision;
    uint32_t base[SEGMENTS]; /* SOC15 register segment offsets in dwords. */
} IPBlock;

static const IPBlock blocks[] = {
    {VCN_HWID, 4, 0, 3, {0x7800, 0x7e00}},                               /* VCN and JPEG */
    {11, 9, 4, 3, {AEMU_MI_GC(0) / 4, 0xa000, 0x2402c00}},               /* GC */
    {42, 4, 4, 2, {AEMU_MI_SDMA(0) / 4, 0x2445400}},                     /* SDMA */
    {108, 7, 9, 0, {0, 0x14, 0xd20, 0x10400, 0x241b000, 0x4040000}},     /* NBIO */
    {40, 4, 4, 2, {0x10a0, 0x240a000}},                                  /* OSSSYS */
    {41, 4, 4, 2, {0xf20, 0x240a400}},                                   /* HDP */
    {34, 1, 8, 0, {0x1a000, 0x2408800}},                                 /* MMHUB */
    {35, 1, 8, 0, {0xc20, 0x2408c00}},                                   /* ATHUB */
    {150, 12, 0, 0, {0x14000, 0x54000, 0x2425800}},                      /* UMC */
    {46, 4, 3, 0, {0x7000, 0x240b800, 0x7c00000}},                       /* DF */
    {4, 13, 0, 3, {0x16800, 0x16a00, 0x2401000, 0x3440000}},             /* SMUIO */
    {3, 13, 0, 6, {0x16600, 0x2400c00}},                                 /* THM */
    {255, 13, 0, 6, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}}, /* MP0 */
    {1, 13, 0, 6, {0x16000, 0xdc0000, 0xe00000, 0xe40000, 0x243fc00}},   /* MP1 */
};

static uint16_t checksum(const uint8_t* data, size_t size) {
    uint16_t sum = 0;
    for (size_t i = 0; i < size; i++) {
        sum += data[i];
    }
    return sum;
}

static void publish(uint8_t* rom, unsigned index, uint8_t* data, unsigned len) {
    uint8_t* entry = rom + 12 + index * 8;
    stw_le_p(entry, data - rom);
    stw_le_p(entry + 2, checksum(data, len));
    stw_le_p(entry + 4, len);
}

/* Data-only ATOM expansion ROM. No executable POST or display routines.
 * Layout from Linux drivers/gpu/drm/amd/include/atomfirmware.h. */
void mi300x_rom_init(uint8_t* rom) {
    enum {
        HEADER = 0x100,
        COMMANDS = 0x140,
        MASTER = 0x200,
        FW = 0x300,
        UMC = 0x380,
        PCI = 0x400,
    };
    static const char label[] = "AEMU-MI300X\0gfx942\0PCIe\0HBM3\0\r\nAEMU MI300X";
    memset(rom, 0, MI300X_ROM_SIZE);
    stw_le_p(rom, 0xaa55);
    rom[2] = MI300X_ROM_SIZE / 512;
    stw_le_p(rom + 0x18, PCI);
    memcpy(rom + PCI, "PCIR", 4);
    stl_le_p(rom + PCI + 4, AEMU_MI300X_ID);
    stw_le_p(rom + PCI + 10, 24);
    rom[PCI + 14] = 0x80;
    rom[PCI + 15] = 0x03;
    stw_le_p(rom + PCI + 16, MI300X_ROM_SIZE / 512);
    rom[PCI + 21] = 0x80; /* last image */

    rom[0x2f] = 4;
    memcpy(rom + 0x30, " 761295520", 10);
    stw_le_p(rom + 0x48, HEADER);
    memcpy(rom + 0x50, "01/01/25 00:00", 14);
    stw_le_p(rom + 0x6e, 0x80);
    memcpy(rom + 0x80, label, sizeof(label));
    stl_le_p(rom + HEADER, 0x02020028); /* ATOM ROM header v2.2 */
    memcpy(rom + HEADER + 4, "ATOM", 4);
    stw_le_p(rom + HEADER + 0x0c, 0x80);
    stl_le_p(rom + HEADER + 0x18, AEMU_MI300X_ID);
    stw_le_p(rom + HEADER + 0x1c, PCI);
    stw_le_p(rom + HEADER + 0x1e, COMMANDS);
    stw_le_p(rom + HEADER + 0x20, MASTER);
    stl_le_p(rom + COMMANDS, 0x01010004);
    stl_le_p(rom + MASTER, 0x0102004a); /* master data table v2.1 */
    stw_le_p(rom + MASTER + 0xc, FW);
    stw_le_p(rom + MASTER + 0x34, UMC);
    stl_le_p(rom + FW, 0x0403006c); /* firmware info v3.4 */
    stl_le_p(rom + FW + 4, 1);
    stl_le_p(rom + FW + 8, 210000);  /* SCLK in units of 10 kHz */
    stl_le_p(rom + FW + 12, 130000); /* MCLK */
    stl_le_p(rom + FW + 24, 0x4c);   /* NBIO BIOS_SCRATCH_0 */
    stl_le_p(rom + FW + 84, MI300X_TMR_SIZE >> 10);
    stl_le_p(rom + UMC, 0x00040054);   /* UMC info v4.0 */
    rom[UMC + 25] = 12;                /* UMC 12.0 */
    rom[UMC + 26] = 0x80;              /* HBM3 */
    rom[UMC + 27] = 2;                 /* ECC enabled */
    stl_le_p(rom + UMC + 28, 10000);   /* 100 MHz reference clock */
    stl_le_p(rom + UMC + 52, 1 << 16); /* ECC capable */
    rom[UMC + 64] = 128;               /* 128 channels on a single virtual AID */
    rom[UMC + 65] = 6;                 /* log2 of channel width in bits */
    rom[MI300X_ROM_SIZE - 1] = -checksum(rom, MI300X_ROM_SIZE);
}

void mi300x_discovery_init(uint8_t* vram, uint64_t size) {
    /* gc_info_v2_1 for a single XCD. The LDS and cache sizes are in KiB. */
    static const uint32_t gc_info[] = {
        4,
        10,
        1,
        0,
        16,
        256,
        0,
        0,
        0,
        0,
        0,
        64,
        8,
        32,
        64,
        1,
        1,
        10,
        32,
        16,
        2,
        64,
        16,
        4096, /* TCPs, L1 vector, SDP, CUs per SQC, L1I, L1S, L2 */
    };
    enum {
        IP_BYTES = IP_HEADER_SIZE + DIE_HEADER_SIZE + ARRAY_SIZE(blocks) * IP_SIZE,
        GC_BYTES = 12 + sizeof(gc_info),
        HARVEST_BYTES = 8 + 32 * 4,
        TOTAL = HEADER_SIZE + IP_BYTES + GC_BYTES + HARVEST_BYTES,
    };
    _Static_assert(TOTAL <= 10240, "discovery table exceeds reserved area");
    assert(size >= MI300X_DISCOVERY_OFFSET);
    uint8_t* rom = vram + (size - MI300X_DISCOVERY_OFFSET);
    memset(rom, 0, TOTAL);
    stl_le_p(rom, 0x28211407);
    stw_le_p(rom + 4, 1);
    stw_le_p(rom + 10, TOTAL);

    uint8_t* ip = rom + HEADER_SIZE;
    stl_le_p(ip, 0x53445049);
    stw_le_p(ip + 4, 4);
    stw_le_p(ip + 6, IP_BYTES);
    stw_le_p(ip + 12, 1);
    stw_le_p(ip + 16, HEADER_SIZE + IP_HEADER_SIZE);
    uint8_t* die = ip + IP_HEADER_SIZE;
    stw_le_p(die + 2, ARRAY_SIZE(blocks));
    for (unsigned i = 0; i < ARRAY_SIZE(blocks); i++) {
        uint8_t* entry = die + DIE_HEADER_SIZE + IP_SIZE * i;
        const IPBlock* b = &blocks[i];
        stw_le_p(entry, b->id);
        entry[3] = SEGMENTS;
        entry[4] = b->major;
        entry[5] = b->minor;
        entry[6] = b->revision;
        for (unsigned j = 0; j < SEGMENTS; j++) {
            stl_le_p(entry + 8 + j * 4, b->base[j]);
        }
    }
    publish(rom, IP_TABLE, ip, IP_BYTES);
    uint8_t* gc = ip + IP_BYTES;
    stl_le_p(gc, 0x4347);
    stw_le_p(gc + 4, 2);
    stw_le_p(gc + 6, 1);
    stl_le_p(gc + 8, GC_BYTES);
    for (unsigned i = 0; i < ARRAY_SIZE(gc_info); i++) {
        stl_le_p(gc + 12 + 4 * i, gc_info[i]);
    }
    publish(rom, GC_TABLE, gc, GC_BYTES);
    uint8_t* harvest = gc + GC_BYTES;
    stl_le_p(harvest, 0x56524148);
    stl_le_p(harvest + 4, 1);
    publish(rom, HARVEST_TABLE, harvest, HARVEST_BYTES);
    stw_le_p(rom + 8, checksum(rom + 10, TOTAL - 10));
}

uint32_t mi300x_discovery_reg(uint32_t byte_offset) {
    switch (byte_offset) {
    case 0x53 * 4:
        return 0x200; /* BIOS_SCRATCH_7, ASIC initialized */
    case 0xd36 * 4:
        return 1 << 24; /* NBIO strap, ASIC revision A1 */
    case 0x16061 * 4:
        return 0x80000000; /* MP0_SMN_C2PMSG_33, table ready */
    case 0x160bf * 4:
        return 1; /* MP0_SMN_C2PMSG_127, UMC only */
    case 0x16a23 * 4:
        return 4; /* SMUIO_MCM_CONFIG, OAM module */
    case 0x16a00 * 4:
        return 4; /* IP_DISCOVERY_VERSION */
    default:
        return 0;
    }
}
