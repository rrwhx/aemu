/* MP1 13.0.6. The SMU runs independently of the MP0 upload path.
 * Registers and message numbers follow Linux's mp_13_0_6_offset.h
 * and pm/swsmu/inc/pmfw_if/smu_v13_0_6_ppsmc.h. */
#include "qemu/host-utils.h"

enum {
    SMU_MSG = 0x16282 * 4, /* MP1_SMN_C2PMSG_66 */
    SMU_ARG = 0x16292 * 4, /* MP1_SMN_C2PMSG_82 */
    SMU_RESP = 0x1629a * 4, /* MP1_SMN_C2PMSG_90 */
    SMU_SW_INT = 0x162c2 * 4,
    SMU_SW_INT_CTRL = 0x162c3 * 4,
    SMU_FLAGS = 0x03b10028,
    SMU_OK = 1,
    SMU_PREREQ = 0xfd,
    SMU_UNKNOWN = 0xfe,
    SMU_FAILED = 0xff,
    SMU_CALCULATE = 1 << 0,
    SMU_DPM_GFXCLK = 1 << 3,
    SMU_GFX_MIN = 500,
    SMU_GFX_MAX = 2100,
    SMU_PPT_MAX = 750,
    SMU_MAX_I2C_CMDS = 24,
    SMU_METRICS_BYTES = 2268, /* MetricsTableV0_t in smu_v13_0_6_pmfw.h */
};

/* IPMI FRU common header, product area, and type/length fields. Use
 * the PCI slot as the stable serial within this machine's root bus. */
static void smu_fru(MIPCI *s)
{
    static const uint8_t prefix[] =
        "\x01\0\0\0\x01\0\0\xfe"
        "\x01\x05\0\xc4" "AEMU" "\xc6" "MI300X" "\xc6" "gfx942"
        "\xc2" "01" "\xc8";
    enum { SERIAL = sizeof(prefix) - 1, CHECKSUM = sizeof(s->smu.fru) - 1 };
    _Static_assert(SERIAL + 8 + 3 <= CHECKSUM, "FRU product area");
    uint8_t *fru = s->smu.fru;
    memcpy(fru, prefix, SERIAL);
    snprintf((char *)fru + SERIAL, 9, "AEMU%04u", (unsigned)s->parent.devfn >> 3);
    memcpy(fru + SERIAL + 8, "\xc0\xc0\xc1", 3);
    for (unsigned i = 8; i < CHECKSUM; i++) {
        fru[CHECKSUM] -= fru[i];
    }
}

static void smu_reset(MIPCI *s)
{
    MISMU *m = &s->smu;
    memset(m, 0, offsetof(MISMU, eeprom));
    m->flags = 1;
    m->response = SMU_OK;
    m->sw_int_ctrl = 1;
    m->gfx_min = SMU_GFX_MIN;
    m->gfx_max = SMU_GFX_MAX;
    smu_fru(s);
}

static bool smu_smn_read(MIPCI *s, uint64_t reg, uint32_t *out)
{
    if (reg != SMU_FLAGS) {
        return false;
    }
    *out = s->smu.flags;
    return true;
}

static bool smu_smn_write(MIPCI *s, uint64_t reg, uint32_t value)
{
    if (reg != SMU_FLAGS) {
        return false;
    }
    s->smu.flags = value & 1;
    return true;
}

/* Fixed clock domains in PPCLK order, with offsets in MetricsTableV0_t.
 * Only GFXCLK has a variable operating point. */
static const struct {
    uint16_t mhz, current, table;
} smu_clocks[] = {
    [0] = { 1000, 132, 1076 }, /* VCLK */
    [1] = { 1000, 148, 1092 }, /* DCLK */
    [2] = { 1200, 116, 1060 }, /* SOC */
    [3] = { 1300, 112, 1044 }, /* UCLK */
    [4] = { 1800, 108, 1028 }, /* FCLK */
    [5] = { 1000, 164, 1108 }, /* LCLK */
};

static uint32_t smu_metrics(MIPCI *s, uint8_t *table)
{
    MISMU *m = &s->smu;
    MachineState *machine = s->parent.parent_obj.machine;
    /* Sample on demand. The single emulated XCC boosts while a compute
     * dispatch is active. Frequencies and utilization use unsigned Q10. */
    bool running = false;
    for (unsigned i = 0; i < CP_QUEUES; i++) {
        running |= s->q[i].computing;
    }
    uint32_t gfx = (running ? m->gfx_max : m->gfx_min) << 10;
    uint32_t busy = running ? 100 << 10 : 0;
    m->gfx_acc += gfx;
    m->busy_acc += busy;
    memset(table, 0, SMU_METRICS_BYTES);
    stl_le_p(table, ++m->samples);
    stl_le_p(table + 40, SMU_PPT_MAX << 10);
    stl_le_p(table + 44, SMU_PPT_MAX << 10);
    uint64_t timestamp = muldiv64(machine_clock_read(machine), 100000000,
                                  machine->clock.frequency);
    stq_le_p(table + 52, timestamp); /* 10 ns */
    stl_le_p(table + 104, m->gfx_max << 10);
    for (unsigned i = 0; i < ARRAY_SIZE(smu_clocks); i++) {
        stl_le_p(table + smu_clocks[i].current, smu_clocks[i].mhz << 10);
        stl_le_p(table + smu_clocks[i].table, smu_clocks[i].mhz << 10);
    }
    stq_le_p(table + 180, m->gfx_acc);
    stl_le_p(table + 1020, SMU_GFX_MAX << 10);
    stl_le_p(table + 1024, SMU_GFX_MIN << 10);
    stl_le_p(table + 1272, busy);
    stq_le_p(table + 1288, m->busy_acc);
    stl_le_p(table + 1372, gfx);
    /* The driver derives its KFD unique_id from AID 0. */
    stq_le_p(table + 1404, pci_device_serial(&s->parent));
    stq_le_p(table + 1436, UINT64_C(0x5843440000000000) | s->parent.devfn);
    return SMU_OK;
}

/* SMU port 0 carries the writable RAS EEPROM (0x54..57) and read-only
 * board FRU (0x58). Both use a two-byte address followed by data bytes.
 * The command format is SwI2cRequest_t in smu13_driver_if_v13_0_6.h. */
static uint32_t smu_i2c(MISMU *m, uint8_t *req)
{
    enum { STOP = 1, RESTART = 2, WRITE = 4 };
    if (req[0] != 0 || (req[1] != 1 && req[1] != 2) ||
        req[3] < 3 || req[3] > SMU_MAX_I2C_CMDS || req[5] != WRITE || req[7] != WRITE) {
        return SMU_FAILED;
    }
    unsigned slave = req[2], count = req[3] - 2;
    unsigned addr = (req[4] << 8) | req[6];
    uint8_t *data = req + 8;
    bool write = data[1] & WRITE;
    if (slave == 0xb0) {
        if (write || addr + count > sizeof(m->fru)) {
            return SMU_FAILED;
        }
    } else if (slave >= 0xa8 && slave <= 0xae && !(slave & 1)) {
        addr |= (slave - 0xa8) << 15;
    } else {
        return SMU_FAILED;
    }
    /* Validate the entire transfer before altering either endpoint. A
     * single-byte read has STOP instead of RESTART on its last command. */
    for (unsigned i = 0; i < count; i++) {
        unsigned cfg = write ? WRITE : 0;
        if (i == count - 1) {
            cfg |= STOP;
        } else if (!write && i == 0) {
            cfg |= RESTART;
        }
        if (data[2 * i + 1] != cfg) {
            return SMU_FAILED;
        }
    }
    for (unsigned i = 0; i < count; i++) {
        if (slave == 0xb0) {
            data[2 * i] = m->fru[addr + i];
        } else if (write) {
            /* Page programming wraps at 256 bytes. Store programmed bits
             * so erased bytes (0xff) need no allocation at reset. */
            unsigned index = (addr & ~255u) | ((addr + i) & 255);
            m->eeprom[index] = ~data[2 * i];
        } else {
            data[2 * i] = ~m->eeprom[(addr + i) % sizeof(m->eeprom)];
        }
    }
    return SMU_OK;
}

static uint32_t smu_command(MIPCI *s)
{
    MISMU *m = &s->smu;
    uint32_t arg = m->argument;
    if (!m->flags) {
        return SMU_PREREQ;
    }
    switch (m->message) {
    case 1: m->argument++; break; /* TestMessage */
    case 2: m->argument = 0x552f00; break; /* MP1 85.47.0 DPM interface */
    case 4: m->argument = 0x08042024; break; /* DriverIfVersion */
    case 5: /* EnableAllSmuFeatures */
        m->features = SMU_CALCULATE | SMU_DPM_GFXCLK;
        break;
    case 6: /* DisableAllSmuFeatures */
        m->features = 0;
        break;
    case 7: /* RequestI2cTransaction */
    case 9: { /* GetMetricsTable */
        /* Both tables fit a single aligned GPU page. Validate the entire
         * range before starting a sample or modifying the EEPROM. */
        bool i2c = m->message == 7;
        if (!m->driver_addr || (!i2c && !(m->features & SMU_CALCULATE))) {
            return SMU_PREREQ;
        }
        if (m->driver_addr & (PAGE_BYTES - 1)) {
            return SMU_FAILED;
        }
        size_t size = i2c ? 4 + 2 * SMU_MAX_I2C_CMDS : SMU_METRICS_BYTES;
        uint8_t *table = mmhub_dma(s, m->driver_addr, size, i2c ? MI_READ | MI_WRITE : MI_WRITE);
        if (!table) {
            return SMU_FAILED;
        }
        return i2c ? smu_i2c(m, table) : smu_metrics(s, table);
    }
    case 8: m->argument = 0x11; break; /* GetMetricsVersion */
    case 0xb: m->argument = m->features; break;
    case 0xc: m->argument = 0; break; /* No features above bit 31 */
    case 0xd: case 0xe: io_write_half(&m->driver_addr, m->message == 0xd, arg); break;
    case 0xf: case 0x10: io_write_half(&m->tools_addr, m->message == 0xf, arg); break;
    case 0x15: /* GetMinDpmFreq */
    case 0x16: /* GetMaxDpmFreq */
    case 0x17: { /* GetDpmFreqByIndex: 0xff requests the last level */
        uint32_t clock = arg >> 16, level = arg & 0xffff;
        if (clock >= ARRAY_SIZE(smu_clocks)) {
            return SMU_FAILED;
        }
        if (level && (m->message != 0x17 || level != 0xff)) {
            return SMU_FAILED;
        }
        m->argument = level ? 0 : smu_clocks[clock].mhz;
        break;
    }
    case 0x19: m->argument = SMU_PPT_MAX; break;
    case 0x1f: /* SetNumBadHbmPagesRetired */
        m->retired_pages = arg;
        break;
    case 0x30: /* SetSoftMinGfxClk */
        if (arg < SMU_GFX_MIN || arg > m->gfx_max) {
            return SMU_FAILED;
        }
        m->gfx_min = arg;
        break;
    case 0x31: /* SetSoftMaxGfxClk */
        if (arg < m->gfx_min || arg > SMU_GFX_MAX) {
            return SMU_FAILED;
        }
        m->gfx_max = arg;
        break;
    case 0x32: m->argument = SMU_GFX_MIN; break;
    case 0x33: m->argument = SMU_GFX_MAX; break;
    case 0x34: /* PrepareForDriverUnload */
        smu_reset(s);
        break;
    case 0x36: case 0x3a: /* No valid MCA banks */
        m->argument = 0;
        break;
    default: return SMU_UNKNOWN;
    }
    return SMU_OK;
}

static bool smu_read(MIPCI *s, uint32_t reg, uint32_t *out)
{
    MISMU *m = &s->smu;
    switch (reg) {
    case SMU_MSG: *out = m->message; break;
    case SMU_ARG: *out = m->argument; break;
    case SMU_RESP: *out = m->response; break;
    case SMU_SW_INT: *out = m->sw_int; break;
    case SMU_SW_INT_CTRL: *out = m->sw_int_ctrl; break;
    default: return false;
    }
    return true;
}

static bool smu_write(MIPCI *s, uint32_t reg, uint32_t value)
{
    MISMU *m = &s->smu;
    switch (reg) {
    case SMU_MSG:
        m->message = value;
        m->response = smu_command(s);
        break;
    case SMU_ARG: m->argument = value; break;
    case SMU_RESP: m->response = value; break;
    case SMU_SW_INT: m->sw_int = value & 0x1ff; break;
    case SMU_SW_INT_CTRL:
        if (value & 0x100) {
            m->sw_int &= ~0x100u;
        }
        m->sw_int_ctrl = value & 1;
        break;
    default: return false;
    }
    return true;
}
