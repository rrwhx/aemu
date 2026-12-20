/* CPU-facing subset of the NVIDIA GSP resource manager ABI.
 * Byte offsets refer to the little-endian wire layouts in
 * g_rpc-structures.h and ctrl/ctrl2080, independent of the host ABI. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/emu-utils.h"
#include "gb100.h"
#include "rm.h"

enum {
    RPC_SET_GUEST_SYSTEM_INFO = 1,
    RPC_ALLOC_MEMORY = 4,
    RPC_FREE = 10,
    RPC_DUP_OBJECT = 21,
    RPC_UNLOAD = 47,
    RPC_SET_GUEST_SYSTEM_INFO_EXT = 64,
    RPC_GET_GSP_STATIC_INFO = 65,
    RPC_UPDATE_BAR_PDE = 70,
    RPC_INIT_TRACE_BUFFER = 228,
};

static const RmLayout layout_r580 = {
    .tpcs = 10,
    .sms = 240,
    .sm_stride = 18,
    .fifo_entry = 100,
    .skyline = 436,
    .gpu_info = 70,
    .channel_engine = 128,
    .ctx_share = 12,
    .ce_mapping = 156,
    .ce_config = 28,
    .intr_size = 2112,
    .intr_categories = 7,
    .trace_buffers = 1,
};

static const RmLayout layout_r620 = {
    .tpcs = 32,
    .sms = 512,
    .sm_stride = 20,
    .fifo_entry = 108,
    .skyline = 724,
    .gpu_info = 73,
    .channel_engine = 136,
    .ctx_share = 16,
    .ce_mapping = 284,
    .ce_config = 32,
    .intr_size = 2128,
    .intr_categories = 8,
    .trace_buffers = 2,
};

typedef struct GspAbi {
    const char* name_tag;
    const RmLayout* layout;
    unsigned major, minor, gpcs, gr_info, ecc;
    /* Fixed GspStaticConfigInfo offsets. GMCAPI uses NVKV instead. */
    unsigned size, gid, regions, length, name, unicode, tesla, bar, client;
} GspAbi;

static const GspAbi rpc_interfaces[] = {
    {
        .name_tag = "AEMU R580",
        .major = 43,
        .minor = 19,
        .layout = &layout_r580,
        .gpcs = 16,
        .gr_info = 58,
        .ecc = 1464,
        .size = 1792,
        .gid = 24,
        .regions = 344,
        .length = 1352,
        .name = 1388,
        .unicode = 1516,
        .tesla = 1651,
        .bar = 1664,
        .client = 1728,
    },
    {
        .name_tag = "AEMU R595",
        .major = 45,
        .minor = 3,
        .layout = &layout_r580,
        .gpcs = 32,
        .gr_info = 59,
        .ecc = 1664,
        .size = 1592,
        .gid = 0,
        .regions = 320,
        .length = 1344,
        .name = 1352,
        .tesla = 1487,
        .bar = 1504,
        .client = 1536,
    },
};

static const GspAbi gmc_v48_12 = {
    .name_tag = "AEMU R620",
    .major = 48,
    .minor = 12,
    .layout = &layout_r620,
    .gpcs = 64,
    .gr_info = 63,
    .ecc = 1824,
};

/* Both encodings describe the same board, internal client and heap.
 * Reserve the low 64 KiB for the two BAR page directories. */
enum {
    FB_START = 65536,
    INTERNAL_CLIENT = 0xc1000001,
    INTERNAL_DEVICE = 0xabcd0080,
    INTERNAL_SUBDEVICE = 0xabcd2080,
};

static const char gpu_name[] = "NVIDIA B200";
static const char gpu_short_name[] = "B200";

/* GRMGR and the cached KGR tables describe the same unpartitioned GPU. */
enum {
    GPC_MASK = (1u << GB100_GPCS) - 1,
    TPC_MASK = (1u << TPCS_PER_GPC) - 1,
};

static void gpu_id(PCIDevice* dev, uint8_t* gid) {
    memcpy(gid, "AEMU GB100", 10);
    stw_le_p(gid + 10, 0);
    stq_le_p(gid + 12, pci_device_serial(dev));
}

/* gmcapi_system_info.h describes the NVKV request. The driver build
 * string is metadata. The GSP advertises its own VGX ABI in the reply. */
static bool system_info(const uint8_t* p, unsigned len, uint64_t bars[3]) {
    enum { GPU_PHYS_ADDR = 0x1010,
           KERNEL_DRIVER_VERSION_STRING = 0x1101 };
    static const uint8_t widths[] = {0, 4, 8, 1, 4, 8};
    bool have_bars = false, have_driver = false;
    while (len) {
        if (len < 8) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 truncated NVKV header bytes=%u\n", len);
            return false;
        }
        unsigned word = ldl_le_p(p), op = word >> 28, key = word & 0xffff;
        unsigned count = ldl_le_p(p + 4);
        p += 8;
        len -= 8;
        /* Type zero stores a scalar in the count word. All other payloads
         * are arrays padded to an eight-byte boundary. */
        if (op >= ARRAY_SIZE(widths) || (op && count > ROUND_DOWN(len, 8) / widths[op])) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 invalid NVKV key=%#x op=%u count=%u remaining=%u\n",
                          key, op, count, len);
            return false;
        }
        if (key == GPU_PHYS_ADDR) {
            if (have_bars || op != 2 || count < 3) {
                return false;
            }
            for (unsigned i = 0; i < 3; ++i) {
                bars[i] = ldq_le_p(p + i * 8);
            }
            have_bars = true;
        } else if (key == KERNEL_DRIVER_VERSION_STRING) {
            if (have_driver || op != 3 || count < 2 || !p[0] || p[count - 1]) {
                return false;
            }
            qemu_log_mask(CPU_LOG_GB100, "gb100 GSP driver=%.24s\n", p);
            have_driver = true;
        }
        unsigned bytes = ROUND_UP(count * widths[op], 8);
        p += bytes;
        len -= bytes;
    }
    return have_bars && have_driver;
}

static uint8_t* kv_u32(uint8_t* p, unsigned key, uint32_t value) {
    stl_le_p(p, key);
    stl_le_p(p + 4, value);
    return p + 8;
}

static uint8_t* kv_u64(uint8_t* p, unsigned key, uint64_t value) {
    stq_le_p(kv_u32(p, 0x20000000 | key, 1), value);
    return p + 16;
}

static uint8_t* kv_bytes(uint8_t* p, unsigned key, const void* value, unsigned bytes) {
    p = kv_u32(p, 0x30000000 | key, bytes);
    memcpy(p, value, bytes);
    memset(p + bytes, 0, ROUND_UP(bytes, 8) - bytes);
    return p + ROUND_UP(bytes, 8);
}

unsigned gsp_rm_init(PCIDevice* dev, Gsp* g, uint8_t* data, unsigned len, unsigned max) {
    uint8_t gid[20];
    const GspAbi* abi = &gmc_v48_12;
    uint64_t bars[ARRAY_SIZE(g->bars)];
    if (!system_info(data, len, bars)) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 invalid GMC_INIT system info bytes=%u\n", len);
        return 0;
    }
    gpu_id(dev, gid);
    /* The request has been consumed. Encode into the GSP message
     * buffer and publish only if the negotiated reply size permits. */
    uint8_t* p = kv_bytes(data, 0x2000, gpu_name, sizeof(gpu_name));
    p = kv_bytes(p, 0x2001, gpu_short_name, sizeof(gpu_short_name));
    p = kv_bytes(p, 0x2002, gid, sizeof(gid));
    p = kv_u32(p, 0x0010, 1); /* One framebuffer region */
    p = kv_u32(p, 0x0012, 2); /* ISO supported */
    p = kv_u32(p, 0x0050, lduw_le_p(dev->config + 0x2c));
    p = kv_u32(p, 0x0051, lduw_le_p(dev->config + 0x2e));
    p = kv_u32(p, 0x0210, (abi->major << 24) | (abi->minor << 16));
    p = kv_u32(p, 0x0ff0, INTERNAL_CLIENT);
    p = kv_u32(p, 0x0ff1, INTERNAL_DEVICE);
    p = kv_u32(p, 0x0ff2, INTERNAL_SUBDEVICE);
    p = kv_u64(p, 0x1000, 1u << 4); /* Tesla branding */
    p = kv_u64(p, 0x1010, gb100_fb_size(dev));
    p = kv_u64(p, 0x1011, FB_START);
    p = kv_u64(p, 0x1012, gb100_fb_size(dev) - 1);
    p = kv_u64(p, 0x1020, GB100_BAR1_PDB);
    p = kv_u64(p, 0x1021, GB100_BAR2_PDB);
    unsigned size = p - data;
    if (size > max) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 GMC_INIT reply needs=%u max=%u\n", size, max);
        return 0;
    }
    memcpy(g->bars, bars, sizeof(bars));
    g->abi = abi;
    g->have_system = g->have_registry = true;
    return size;
}

static void static_info(PCIDevice* dev, const GspAbi* abi, uint8_t* p) {
    memset(p, 0, abi->size);
    /* NV2080_CTRL_GPU_GET_GID_INFO_PARAMS starts with index and flags.
     * R580 places the structure after grCapsBits. R595 puts it first. */
    stl_le_p(p + abi->gid + 8, 20);
    gpu_id(dev, p + abi->gid + 12);
    uint8_t* fb = p + abi->regions;
    stl_le_p(fb, 1);
    stq_le_p(fb + 8, FB_START);
    stq_le_p(fb + 16, gb100_fb_size(dev) - 1);
    fb[8 + 29] = 1; /* Also available for isochronous allocations. */
    stq_le_p(p + abi->length, gb100_fb_size(dev));
    if (abi->unicode) {
        /* R580 also carries memory partition details and a UTF-16 name. */
        stq_le_p(p + abi->length + 8, 1);
        stl_le_p(p + abi->length + 16, 1024);
        stl_le_p(p + abi->length + 20, 0x14); /* HBM3 */
        stq_le_p(p + abi->length + 24, 1);
        for (unsigned i = 0; i < sizeof(gpu_name); i++) {
            stw_le_p(p + abi->unicode + 2 * i, gpu_name[i]);
        }
    }
    memcpy(p + abi->name, gpu_name, sizeof(gpu_name));
    memcpy(p + abi->name + 64, gpu_short_name, sizeof(gpu_short_name));
    p[abi->tesla] = 1;
    stq_le_p(p + abi->bar, GB100_BAR1_PDB);
    stq_le_p(p + abi->bar + 8, GB100_BAR2_PDB);
    stl_le_p(p + abi->bar + 20, lduw_le_p(dev->config + 0x2c));
    stl_le_p(p + abi->bar + 24, lduw_le_p(dev->config + 0x2e));
    stl_le_p(p + abi->client, INTERNAL_CLIENT);
    stl_le_p(p + abi->client + 4, INTERNAL_DEVICE);
    stl_le_p(p + abi->client + 8, INTERNAL_SUBDEVICE);
}

/* Both discovery tables describe the same engines. R580 uses different
 * namespaces for the engine class ID, RM type, PTOP type and interrupt. */
const GspEngine gb100_engines[ENGINE_COUNT] = {
    [ENGINE_GR] = {"GR0", 0xd334df00, 1, 0, 84, 0, 0x400000, 0, 0,
                   GSP_GR_STALL_VECTOR, GSP_GR_NONSTALL_VECTOR, 384},
    [ENGINE_CE0] = {"CE0", 0x793ceb00, 9, 0x13, 15, 16, 0x104000, 1, 0,
                    GSP_CE0_STALL_VECTOR, GSP_CE0_NONSTALL_VECTOR, 65},
    [ENGINE_CE1] = {"CE1", 0x793ceb01, 10, 0x13, 16, 17, 0x105000, 0, 1,
                    GSP_CE1_STALL_VECTOR, GSP_CE1_NONSTALL_VECTOR, 66},
};

static void engine_interrupt(uint8_t* p, unsigned index) {
    const GspEngine* engine = &gb100_engines[index];
    stw_le_p(p, engine->irq);
    stl_le_p(p + 8, engine->stall);
    stl_le_p(p + 12, engine->nonstall);
}

static void device_info(uint8_t* data) {
    stl_le_p(data, ARRAY_SIZE(gb100_engines));
    for (unsigned i = 0; i < ARRAY_SIZE(gb100_engines); i++) {
        uint8_t* p = data + 4 + i * 48;
        stl_le_p(p, gb100_engines[i].fault);
        stl_le_p(p + 4, gb100_engines[i].local);
        stl_le_p(p + 8, gb100_engines[i].top);
        stl_le_p(p + 12, i);
        stl_le_p(p + 16, gb100_engines[i].base);
        stl_le_p(p + 20, 1);
        stl_le_p(p + 24, gb100_engines[i].local);
        stl_le_p(p + 28, 0x800000 + gb100_engines[i].runlist * 0x1000);
    }
}

static void fifo_info(uint8_t* data, unsigned stride) {
    if (ldl_le_p(data)) {
        return;
    }
    stl_le_p(data + 4, ARRAY_SIZE(gb100_engines) + 1);
    for (unsigned i = 0; i < ARRAY_SIZE(gb100_engines); i++) {
        uint8_t* p = data + 12 + i * stride;
        stl_le_p(p, gb100_engines[i].desc);
        stl_le_p(p + 4, i);
        stl_le_p(p + 8, gb100_engines[i].rm);
        stl_le_p(p + 12, gb100_engines[i].runlist);
        stl_le_p(p + 16, gb100_engines[i].fault);
        stl_le_p(p + 24, i);
        stl_le_p(p + 32, gb100_engines[i].irq);
        stl_le_p(p + 36, gb100_engines[i].top);
        stl_le_p(p + 40, gb100_engines[i].local);
        stl_le_p(p + 44, 0x800000 + gb100_engines[i].runlist * 0x1000);
        stl_le_p(p + 48, 1); /* Host driven */
        stl_le_p(p + 52, gb100_engines[i].local);
        stl_le_p(p + 56, 0x900000 + gb100_engines[i].runlist * 0x10000);
        /* PBDMA IDs, fault IDs, count and name follow engineData,
         * which gained two additional words in R620. */
        uint8_t* dma = p + stride - 36;
        stl_le_p(dma, gb100_engines[i].runlist);
        stl_le_p(dma + 8, 0x80 + gb100_engines[i].runlist);
        stl_le_p(dma + 16, 1);
        memcpy(dma + 20, gb100_engines[i].name, 4);
    }
    uint8_t* sw = data + 12 + ARRAY_SIZE(gb100_engines) * stride;
    stl_le_p(sw, 0x95a6f500);
    stl_le_p(sw + 8, 0x22);
    memcpy(sw + stride - 16, "SW", 3);
}

/* Clock information is for discovery only. Both modeled domains have
 * just one fixed operating point. The values do not schedule work. */
static uint32_t clock_khz(unsigned domain) {
    return domain == 1 ? 1000000 : domain == 16 ? 2000000
                                                : 0;
}

/* Logical CE0 has a dedicated runlist. CE1 shares runlist zero.
 * R580 requires SYSMEM and P2P on an asynchronous CE even on a single GPU. */
static const uint16_t ce_caps[] = {0x6c, 0x6f};

/* Validate all DMA pages before replacing a fault or access buffer. */
static bool register_pages(PCIDevice* dev, uint64_t* pages, unsigned count, const uint8_t* p) {
    for (unsigned i = 0; i < count; i++) {
        uint64_t addr = ldq_le_p(p + i * 8);
        if (!gsp_map_page(dev, addr, DMA_WRITE)) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 invalid notification page=%u addr=%#" PRIx64 "\n",
                          i, addr);
            return false;
        }
    }
    for (unsigned i = 0; i < count; i++) {
        pages[i] = ldq_le_p(p + i * 8);
    }
    return true;
}

static uint32_t control(PCIDevice* dev, Gsp* g, uint8_t* input, unsigned bytes) {
    uint32_t len;
    if (!gsp_control_length(input, bytes, &len) || len > bytes - RM_CONTROL_HEADER) {
        return NV_ERR_NOT_SUPPORTED;
    }
    const RmLayout* layout = g->abi->layout;
    uint32_t cmd = ldl_le_p(input + 8);
    uint8_t* p = input + RM_CONTROL_HEADER;
    qemu_log_mask(CPU_LOG_GB100, "gb100 control=%#010x object=%#x bytes=%u\n",
                  cmd, ldl_le_p(input + 4), len);
    switch (cmd) {
    case 0x90cd0101: /* ENABLE_EVENTS */
    case 0x90cd0102: /* UPDATE_GET */
        if (!rm_event_control(dev, g, ldl_le_p(input), ldl_le_p(input + 4), cmd, p, len)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x20800810: { /* BIOS_GET_INFO_V2. No board VBIOS is installed. */
        if (len != 124 || (uint32_t)ldl_le_p(p) > 15) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < (uint32_t)ldl_le_p(p); i++) {
            uint8_t* info = p + 4 + i * 8;
            if ((uint32_t)ldl_le_p(info) > 1) {
                return NV_ERR_NOT_SUPPORTED;
            }
            stl_le_p(info + 4, 0);
        }
        break;
    }
    case 0x208f1105: { /* GPU_VERIFY_INFOROM, no InfoROM to verify */
        GspObject* diag = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (len != 8 || !diag || diag->type != 0x208f) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stq_le_p(p, 0);
        break;
    }
    case 0x20801357: /* FB_QUERY_DRAM_ENCRYPTION_INFOROM_SUPPORT */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 0);
        break;
    case 0x20802068: /* PERF_GET_CURRENT_PSTATE, P0 bitmask */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 1);
        break;
    case 0x20800a0f: /* INTERNAL_UVM_GET_ACCESS_CNTR_BUFFER_ENABLED */
        if (len != 1) {
            return NV_ERR_NOT_SUPPORTED;
        }
        p[0] = 1;
        break;
    case 0x20800a1d:   /* INTERNAL_UVM_REGISTER_ACCESS_CNTR_BUFFER */
    case 0x20800a1e: { /* INTERNAL_UVM_UNREGISTER_ACCESS_CNTR_BUFFER */
        bool add = cmd == 0x20800a1d;
        if (len != (add ? 520 : 4) || (uint32_t)ldl_le_p(p) >= ARRAY_SIZE(g->access)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned index = ldl_le_p(p);
        if (!add) {
            g->access[index] = (AccessBuffer){.config = GSP_ACCESS_CONFIG_RESET};
        } else if (ldl_le_p(p + 4) != GSP_ACCESS_SIZE ||
                   !register_pages(dev, g->access[index].pages, ARRAY_SIZE(g->access[index].pages),
                                   p + 8)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    }
    case 0x20800a59: /* INTERNAL_GMMU_GET_STATIC_INFO */
        if (len != 16) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, GSP_FAULT_SIZE);
        stl_le_p(p + 4, 0);
        stl_le_p(p + 8, GSP_FAULT_SIZE);
        stl_le_p(p + 12, 0);
        break;
    case 0x20800a9b: /* INTERNAL_GMMU_REGISTER_FAULT_BUFFER */
        if (len != 2064 || ldl_le_p(p + 8) != GSP_FAULT_SIZE ||
            !register_pages(dev, g->fault_buffer, ARRAY_SIZE(g->fault_buffer), p + 16)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x20800a9c: /* INTERNAL_GMMU_UNREGISTER_FAULT_BUFFER */
        if (len) {
            return NV_ERR_NOT_SUPPORTED;
        }
        g->fault_get = g->fault_put = 0;
        memset(g->fault_buffer, 0, sizeof(g->fault_buffer));
        break;
    case 0x20800a9d: /* INTERNAL_GMMU_REGISTER_CLIENT_SHADOW_FAULT_BUFFER */
        if (len != 24032 || ldl_le_p(p + 8) != GSP_FAULT_SIZE || ldl_le_p(p + 12) ||
            ldl_le_p(p + 24016) || ldq_le_p(p + 24024) ||
            !gsp_map_page(dev, ldq_le_p(p), DMA_RW) ||
            !register_pages(dev, g->fault_shadow, ARRAY_SIZE(g->fault_shadow), p + 16)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        g->shadow_queue = ldq_le_p(p);
        break;
    case 0x20800a9e: /* INTERNAL_GMMU_UNREGISTER_CLIENT_SHADOW_FAULT_BUFFER */
        if (len != 4 || ldl_le_p(p)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        g->shadow_queue = 0;
        memset(g->fault_shadow, 0, sizeof(g->fault_shadow));
        break;
    case 0x90e60102: { /* MASTER_GET_VIRTUAL_FUNCTION_ERROR_CONT_INTR_MASK */
        GspObject* master = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (!master || master->type != 0x90e6 || len != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        /* This device has neither ECC nor NVLink interrupt sources. */
        memset(p, 0, len);
        break;
    }
    case 0x20803601: /* GSP_GET_FEATURES */
        if (len != 72) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        p[0] = 1; /* UVM_ENABLED */
        p[4] = p[5] = 1;
        memcpy(p + 6, g->abi->name_tag, strlen(g->abi->name_tag) + 1);
        break;
    case 0x2080a001: /* P-states: P0, graphics and memory */
        if (len != 16) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 1);
        stl_le_p(p + 4, 1);
        stl_le_p(p + 8, 2);
        stl_le_p(p + 12, 0x11);
        break;
    case 0x2080a084: /* Performance state capabilities */
    case 0x2080a009: /* Current P-state index */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, cmd == 0x2080a084);
        break;
    case 0x2080a026: { /* Virtual P-state frequencies */
        if (len != 532 || (unsigned)ldl_le_p(p + 16) > 32) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p + 8, (ldl_le_p(p + 8) & 0x10000000) | 4);
        stl_le_p(p + 12, 1);
        for (unsigned i = 0; i < ldl_le_p(p + 16); i++) {
            uint8_t* entry = p + 20 + i * 16;
            uint32_t khz = clock_khz(ldl_le_p(entry));
            if (!khz) {
                return NV_ERR_NOT_SUPPORTED;
            }
            stl_le_p(entry + 4, 0);
            stl_le_p(entry + 8, khz);
            stl_le_p(entry + 12, 0);
        }
        break;
    }
    case 0x20809001: /* Fixed clock domains, no programmable P-states. */
        if (len != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, ldl_le_p(p + 4) ? 0 : 0x11);
        break;
    case 0x20809004: { /* CLK_GET_INFO_V2 */
        if (len < 8 || (unsigned)ldl_le_p(p + 4) > (len - 8) / 48) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 0);
        for (unsigned i = 0; i < ldl_le_p(p + 4); i++) {
            uint8_t* d = p + 8 + i * 48;
            unsigned domain = ldl_le_p(d + 4);
            if (domain != 1 && domain != 16) {
                return NV_ERR_NOT_SUPPORTED;
            }
            uint32_t khz = clock_khz(domain);
            stl_le_p(d, 0);
            stl_le_p(d + 8, khz);
            stl_le_p(d + 12, khz);
        }
        break;
    }
    case 0x20809009: /* Public clock domains. */
        if (len != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 0);
        stl_le_p(p + 4, 5); /* graphics and memory */
        break;
    case 0x20809064: { /* Public to internal clock domain mapping */
        if (len != 520 || (unsigned)ldl_le_p(p + 4) > 32) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < ldl_le_p(p + 4); ++i) {
            uint8_t* d = p + 8 + i * 16;
            unsigned domain = ldl_le_p(d);
            if (domain != 1 && domain != 4) {
                return NV_ERR_NOT_SUPPORTED;
            }
            stl_le_p(d + 4, domain == 1 ? 1 : 0x10);
            stl_le_p(d + 8, 1);
            stl_le_p(d + 12, 100);
        }
        break;
    }
    case 0x20808159: { /* R580 private per-device byte properties */
        if (len != 332) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned count = ldl_le_p(p);
        if (!count || count > 41) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < count; i++) {
            uint8_t* pair = p + 4 + i * 8;
            if ((unsigned)ldl_le_p(pair) >= 41) {
                return NV_ERR_NOT_SUPPORTED;
            }
            /* No optional byte properties set on this model. */
            stl_le_p(pair + 4, 0);
        }
        break;
    }
    case 0x20803801: { /* GRMGR_GET_GR_FS_INFO */
        if (len != 1928 || lduw_le_p(p) > 96) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < lduw_le_p(p); i++) {
            uint8_t* q = p + 8 + 20 * i;
            unsigned type = lduw_le_p(q);
            uint32_t status = 0;
            switch (type) {
            case 1: /* GPC_COUNT */
                stl_le_p(q + 8, GB100_GPCS);
                break;
            case 6:
            case 11:
                stl_le_p(q + 8, 1); /* one system pipe */
                break;
            case 2:
            case 3:
            case 4:
            case 10:
                if (ldl_le_p(q + 8)) {
                    status = 0x1f;
                } else {
                    /* TPC and PPC masks are separate queries. */
                    stl_le_p(q + 12, type == 3 ? TPC_MASK : type == 4);
                }
                break;
            case 9:
                stl_le_p(q + 8, 0);
                break;
            case 12: /* GFX_CAPABLE_GPC_MASK follows swizzId and grIdx. */
                stl_le_p(q + 16, GPC_MASK);
                break;
            default:
                status = NV_ERR_NOT_SUPPORTED;
            }
            stl_le_p(q + 4, status);
        }
        break;
    }
    case 0x2080012f: /* GPU_QUERY_ECC_STATUS */
        if (len != g->abi->ecc) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len - 22); /* Leave flags and GR route unchanged. */
        break;
    case 0x20801303: { /* FB_GET_INFO_V2 */
        if (len != 1028) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned count = ldl_le_p(p);
        if (!count || count > 128) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < count; i++) {
            uint8_t* item = p + 4 + i * 8;
            unsigned key = ldl_le_p(item) & 0xffffff;
            uint32_t value;
            switch (key) {
            case 4:
            case 0x14:
            case 0x19:
            case 0x1a:
            case 0x22:
            case 0x23:
            case 0x2b:
                value = 1;
                break;
            case 5:
            case 7:
            case 8:
            case 9:
            case 10:
            case 0x1d:
            case 0x1f:
            case 0x20:
                value = gb100_fb_size(dev) >> 10;
                break;
            case 11:
                value = 1024;
                break;
            case 13:
                value = 0x14;
                break;
            case 0x10:
            case 0x11:
            case 0x17:
            case 0x18:
            case 0x1b:
            case 0x1e:
            case 0x24 ... 0x2a:
            case 0x2f ... 0x3a:
                value = 0;
                break;
            case 0x3b:
                value = UINT32_MAX;
                break;
            default:
                return NV_ERR_NOT_SUPPORTED;
            }
            stl_le_p(item + 4, value);
        }
        break;
    }
    case 0x20801830: /* BUS_GET_PCIE_CPL_ATOMICS_CAPS */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 0); /* Only the host completes AtomicOps. */
        break;
    case 0x20801829:   /* BUS_GET_PCIE_REQ_ATOMICS_CAPS */
    case 0x2080182a: { /* BUS_GET_PCIE_SUPPORTED_GPU_ATOMICS */
        bool raw = cmd == 0x20801829;
        if (len != (raw ? 12 : 112) || (uint32_t)ldl_le_p(p) > 2) {
            return NV_ERR_NOT_SUPPORTED;
        }
        /* The GPU capability is independent of the host bridge. SYSMEM
         * requires Requester Enable. There is no P2P completer. */
        unsigned type = ldl_le_p(p);
        bool supported = type == 1 || (type == 0 && pci_atomic_enabled(dev));
        qemu_log_mask(CPU_LOG_GB100, "gb100 atomic caps type=%u requester=%u supported=%u\n",
                      type, pci_atomic_enabled(dev), supported);
        memset(p + 8, 0, len - 8);
        if (!supported) {
            break;
        }
        if (raw) {
            stl_le_p(p + 8, 0x7f); /* FetchAdd/Swap 32,64 and CAS 32,64,128. */
            break;
        }
        enum {
            SCALAR = 1,
            REDUCE = 4,
            B32 = 8,
            B64 = 16,
            B128 = 32,
            SIGNED = 64,
            UNSIGNED = 128,
            INTEGER = SCALAR | B32 | B64 | SIGNED | UNSIGNED,
        };
        static const uint8_t attributes[13] = {
            [0] = INTEGER | REDUCE,
            [8] = INTEGER,
            [9] = INTEGER | B128,
        };
        for (unsigned i = 0; i < ARRAY_SIZE(attributes); i++) {
            uint8_t* info = p + 8 + 8 * i;
            info[0] = attributes[i] != 0;
            stl_le_p(info + 4, attributes[i]);
        }
        break;
    }
    case 0x20801823: { /* BUS_GET_INFO_V2. PCIe Gen3 x8 as in endpoint_caps. */
        if (len != 420) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned count = ldl_le_p(p);
        if (!count || count > 52) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < count; i++) {
            uint8_t* item = p + 4 + i * 8;
            unsigned key = ldl_le_p(item);
            uint32_t value;
            switch (key) {
            case 0:
                value = 3;
                break;
            case 1:
                value = dev->config[0x3c];
                break;
            case 3:
            case 0x16:
                value = 0x83;
                break;
            case 7:
            case 0x17:
                value = 0x83u << 16;
                break;
            case 0x14:
                value = 3;
                break;
            case 0x2d:
                value = 0x222083;
                break;
            case 0x18:
            case 0x19:
            case 0x1a:
            case 0x1b:
            case 0x1c ... 0x2c:
                value = 0;
                break;
            default:
                return NV_ERR_NOT_SUPPORTED;
            }
            stl_le_p(item + 4, value);
        }
        break;
    }
    case 0x20800102: { /* GPU_GET_INFO_V2 */
        unsigned capacity = layout->gpu_info;
        if (len != 4 + capacity * 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned count = ldl_le_p(p);
        if (!count || count > capacity) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < count; i++) {
            uint8_t* item = p + 4 + i * 8;
            uint32_t key = ldl_le_p(item);
            if (!(key >> 31)) {
                continue;
            }
            if (key != 0x80000011u) {
                qemu_log_mask(CPU_LOG_GB100, "gb100 unsupported GPU info key=%#x\n", key);
                return NV_ERR_NOT_SUPPORTED;
            }
            /* Leave CPU-RM's locally resolved answers alone. */
            stl_le_p(item, key & 0x7fffffff);
            stl_le_p(item + 4, 1);
        }
        break;
    }
    case 0x20800a9a: /* PERF_BOOST_SET_2X, fixed performance. */
        if (len != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x20800a4c: /* SMC mode disabled */
    case 0x402c0101: /* I2C, no ports */
        memset(p, 0, len);
        break;
    case 0x2080012b: { /* GPU_PROMOTE_CTX */
        if (len != 560 || (unsigned)ldl_le_p(p + 40) > 16) {
            return NV_ERR_NOT_SUPPORTED;
        }
        uint32_t client = ldl_le_p(p + 12), id = ldl_le_p(p + 16);
        GspObject* channel = rm_lookup(g, client, id);
        if (!channel || (channel->type != 0xc96f && channel->type != 0xc36f)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (unsigned i = 0; i < ldl_le_p(p + 40); ++i) {
            uint8_t* entry = p + 48 + 32 * i;
            unsigned kind = lduw_le_p(entry + 28);
            if (kind >= ARRAY_SIZE(channel->context)) {
                return NV_ERR_NOT_SUPPORTED;
            }
            channel->context[kind] = ldq_le_p(entry + 8);
        }
        break;
    }
    case 0x20801702: /* MC_SERVICE_INTERRUPTS. Requests retire inline. */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x83de0309: { /* DEBUG_SET_EXCEPTION_MASK */
        GspObject* obj = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (len != 4 || !obj || obj->type != 0x83de) {
            return NV_ERR_NOT_SUPPORTED;
        }
        obj->event = ldl_le_p(p);
        break;
    }
    case 0x00802009:   /* PERF_CUDA_LIMIT_SET_CONTROL */
    case 0x00802004: { /* PERF_CUDA_LIMIT_DISABLE */
        bool enable = cmd == 0x00802009;
        if (len != (unsigned)enable) {
            return NV_ERR_NOT_SUPPORTED;
        }
        g->cuda_limit = enable && p[0];
        break;
    }
    case 0x20801210: { /* GR_SET_CTXSW_PREEMPTION_MODE */
        if (len != 32) {
            return NV_ERR_NOT_SUPPORTED;
        }
        GspObject* chan = rm_lookup(g, ldl_le_p(input), ldl_le_p(p + 4));
        if (!chan || (!chan->channel && chan->type != 0xa06c)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        chan->gfx_preempt = ldl_le_p(p + 8);
        chan->compute_preempt = ldl_le_p(p + 12);
        break;
    }
    case 0xa06c0107:   /* SET_INTERLEAVE_LEVEL */
    case 0xa06c0108: { /* GET_INTERLEAVE_LEVEL */
        GspObject* group = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (!group || group->type != 0xa06c || len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        if (cmd == 0xa06c0108) {
            stl_le_p(p, group->interleave);
        } else if ((uint32_t)ldl_le_p(p) <= 2) {
            group->interleave = ldl_le_p(p);
        } else {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    }
    case 0xa06c0103:   /* SET_TIMESLICE */
    case 0xa06c0104:   /* GET_TIMESLICE */
    case 0xa06c0105: { /* PREEMPT */
        GspObject* group = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (!group || group->type != 0xa06c || len != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        if (cmd == 0xa06c0103) {
            group->timeslice = ldq_le_p(p);
        } else if (cmd == 0xa06c0104) {
            stq_le_p(p, group->timeslice);
        } else {
            /* Guest MMIO runs between quanta. No engine is executing
             * here, so even a synchronous preempt can complete now. */
            group->preempt = true;
        }
        break;
    }
    case 0xa06c010a: { /* PROMOTE_FAULT_METHOD_BUFFERS */
        GspObject* group = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (!group || group->type != 0xa06c || len != 88 || (uint32_t)ldl_le_p(p + 80) > 2) {
            return NV_ERR_NOT_SUPPORTED;
        }
        for (int i = 0; i < ldl_le_p(p + 80); ++i) {
            group->methods[i] = ldq_le_p(p + i * 32);
        }
        break;
    }
    case 0xa06f0112: { /* STOP_CHANNEL */
        GspObject* c = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (len != 1 || !c || !c->channel || (c->channel->running && !p[0])) {
            return NV_ERR_NOT_SUPPORTED;
        }
        gb100_stop_grid(c->channel);
        c->scheduled = c->channel->bound = false;
        break;
    }
    case 0x2080012c: { /* GPU_EVICT_CTX */
        if (len != 20) {
            return NV_ERR_NOT_SUPPORTED;
        }
        /* No persistent engine context remains after the channel stops. */
        GspObject* o = rm_lookup(g, ldl_le_p(p + 12), ldl_le_p(p + 16));
        if (!o || (!o->channel && o->type != 0xa06c) || (o->channel && o->channel->running)) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 evict client=%#x object=%#x cid=%u type=%#x\n",
                          ldl_le_p(p + 12), ldl_le_p(p + 16), ldl_le_p(p + 8), o ? o->type : 0);
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    }
    case 0xa06c0101:   /* Channel group */
    case 0xa06f0103: { /* Individual GPFIFO */
        uint32_t client = ldl_le_p(input);
        GspObject* object = rm_lookup(g, client, ldl_le_p(input + 4));
        bool group = cmd == 0xa06c0101;
        if (len != 3 || !client || !object || group != (object->type == 0xa06c) ||
            (!group && !object->channel)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        if (!p[2]) {
            object->scheduled = p[0];
            for (GspChannel* c = g->channels; group && c; c = c->next) {
                if (c->group == object) {
                    c->owner->scheduled = object->scheduled;
                }
            }
            if (object->scheduled) {
                device_timer_kick(&((GB100*)dev)->work);
            }
        }
        break;
    }
    case 0x20800a2a: { /* INTERNAL_STATIC_KGR_GET_INFO */
        if (len != g->abi->gr_info * 8 * 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        /* NV0080_CTRL_GR_INFO. R620 uses SHADER_PIPE_SUB_COUNT (9)
         * as the total TPC count (nv_gpu_ops.c, tpcCount), and uses
         * that count with SM_PER_TPC (32) for the %nsmid bound. */
        static const uint32_t values[63] = {
            [3] = 256,
            [4] = 256,
            [7] = GB100_GPCS,
            [8] = 2,
            [9] = GB100_TPCS,
            [12] = 0xa00,
            [13] = THREADS_PER_SM / LANES,
            [14] = LANES,
            [17] = 32,
            [18] = 32,
            [19] = 128,
            [20] = GB100_GPCS,
            [21] = 1,
            [23] = TPCS_PER_GPC,
            [24] = 1,
            [27] = 1,
            [28] = 1,
            [29] = 128 * GB100_SMS,
            [30] = TPCS_PER_GPC,
            [32] = SMS_PER_TPC,
            [35] = 4 * GB100_SMS,
            [36] = 1,
            [37] = 1,
            [38] = 1,
            [39] = 1,
            [40] = 1,
            [42] = TPCS_PER_GPC,
            [44] = 1,
            [45] = 1,
            [46] = 1,
            [53] = 1,
            [54] = 1,
            [56] = GB100_GPCS,
            [57] = 1,
        };
        memset(p, 0, len);
        for (unsigned i = 0; i < g->abi->gr_info; ++i) {
            stl_le_p(p + i * 8, i);
            stl_le_p(p + i * 8 + 4, values[i]);
        }
        break;
    }
    case 0x20800a26: { /* INTERNAL_STATIC_KGR_GET_FLOORSWEEPING_MASKS */
        /* Five GPC arrays, the TPC-to-PES map and four scalar fields. */
        unsigned group = g->abi->gpcs * 4;
        unsigned fixed = 16 + layout->tpcs * 4;
        if (len != 8 * (5 * group + fixed)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        stl_le_p(p, GPC_MASK);                           /* gpcMask */
        stl_le_p(p + 4, TPC_MASK);                       /* tpcMask[0] */
        stl_le_p(p + group + 4, TPCS_PER_GPC);           /* tpcCount[0] */
        stl_le_p(p + 2 * group + 4, GPC_MASK);           /* physGpcMask */
        stl_le_p(p + 2 * group + 8, 1);                  /* mmuPerGpc[0] */
        stl_le_p(p + 3 * group + fixed - 8, 1);          /* numPesPerGpc[0] */
        stl_le_p(p + 5 * group + fixed - 8, GPC_MASK);   /* physGfxGpcMask */
        stl_le_p(p + 5 * group + fixed - 4, GB100_TPCS); /* numGfxTpc */
        break;
    }
    case 0x20800a22: { /* INTERNAL_STATIC_KGR_GET_GLOBAL_SM_ORDER */
        unsigned end = layout->sms * layout->sm_stride;
        if (len != 8 * (end + 4)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        /* R620 inserted virtualDpcId after virtualGpcId. The last
         * three fields keep their offsets relative to the record end. */
        for (unsigned i = 0; i < GB100_SMS; ++i) {
            uint8_t* sm = p + i * layout->sm_stride;
            unsigned tpc = i / SMS_PER_TPC;
            stw_le_p(sm + 2, tpc);
            stw_le_p(sm + 4, i % SMS_PER_TPC);
            stw_le_p(sm + 6, tpc);
            stw_le_p(sm + layout->sm_stride - 8, tpc);
            stw_le_p(sm + layout->sm_stride - 2, tpc);
        }
        stw_le_p(p + end, GB100_SMS);
        stw_le_p(p + end + 2, GB100_TPCS);
        break;
    }
    case 0x20800a34: /* No SM issue rate limits. */
    case 0x20800b03: /* No per-SM modifiers. */
    case 0x20800b05: /* No SM throttling. */
    case 0x20800a3d: /* No FECS trace records. */
    case 0x20800a3f:
    case 0x20800a48: /* No optional graphics properties. */
        memset(p, 0, len);
        break;
    case 0x20800aa2: /* GRMGR_GET_SKYLINE_INFO: no MIG partitions */
        if (len != layout->skyline) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        break;
    case 0x20800a30: /* PPC masks */
        if (len != 8 * g->abi->gpcs * 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        stl_le_p(p, 1);
        break;
    case 0x20800a32: /* Context buffers for the one physical engine. */
        if (len != 1664) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        stl_le_p(p, GSP_PAGE_SIZE);
        stl_le_p(p + 4, GSP_PAGE_SIZE);
        stl_le_p(p + 9 * 8, GSP_PAGE_SIZE); /* PM context */
        stl_le_p(p + 9 * 8 + 4, GSP_PAGE_SIZE);
        stl_le_p(p + 16 * 8, GSP_PAGE_SIZE); /* GR patch list */
        stl_le_p(p + 16 * 8 + 4, GSP_PAGE_SIZE);
        break;
    case 0x20802a02:   /* CE_GET_CE_PCE_MASK */
    case 0x20802a07:   /* CE_GET_PHYSICAL_CAPS */
    case 0x20802a0c: { /* CE_GET_LCE_SHIM_INFO */
        if (len != (cmd == 0x20802a0c ? 12 : 8)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned index = (uint32_t)ldl_le_p(p) - 9; /* NV2080_ENGINE_TYPE_COPY0 */
        if (index >= ARRAY_SIZE(ce_caps)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        if (cmd == 0x20802a02) {
            stl_le_p(p + 4, index == 0); /* PCE0 serves CE0. */
        } else if (cmd == 0x20802a0c) {
            stl_le_p(p + 4, 0); /* Both LCEs are in shim zero. */
            stl_le_p(p + 8, index);
        } else {
            stw_le_p(p + 4, ce_caps[index]);
        }
        break;
    }
    case 0x20802a0b: /* CE_GET_ALL_PHYSICAL_CAPS */
        if (len != 136) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        for (unsigned i = 0; i < ARRAY_SIZE(ce_caps); i++) {
            stw_le_p(p + 2 * i, ce_caps[i]);
        }
        stq_le_p(p + 128, (1u << ARRAY_SIZE(ce_caps)) - 1);
        break;
    case 0x20802a12: /* CE_IS_DECOMP_LCE_ENABLED */
        if (len != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        p[4] = 0;
        break;
    case 0x20802a0d: /* CE_UPDATE_PCE_LCE_MAPPINGS_V2 */
        if (len != layout->ce_mapping || ldl_le_p(p + len - 4) || ldl_le_p(p)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        /* This single-hub configuration only routes PCE0 to CE0. */
        break;
    case 0x20802a06: /* CE_UPDATE_CLASS_DB: CE0 is available. */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 0);
        break;
    case 0x20802a0e: /* CE_GET_HUB_PCE_MASK_V2: connect PCE0 to hub 0. */
        if (len != 136 || ldl_le_p(p + 132)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, 132);
        stl_le_p(p, 1);
        break;
    case 0x20802a08: /* CE_GET_FAULT_METHOD_BUFFER_SIZE */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p, 4096);
        break;
    case 0x20802a0f: { /* PCE_CONFIG_FOR_LCE_TYPE */
        if (len != layout->ce_config) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned type = ldl_le_p(p);
        bool copy = type == 1 || type == 6 || type == 7;
        for (unsigned i = 8; i < 28; i += 4) {
            stl_le_p(p + i, copy);
        }
        if (len == 32) {
            stl_le_p(p + 28, 1); /* SAME_SHIM */
        }
        break;
    }
    case 0x20800a38: /* FECS tracing disabled. */
        if (len != 24) {
            return NV_ERR_NOT_SUPPORTED;
        }
        p[16] = 0;
        break;
    case 0x00801813:   /* DMA_SET_PAGE_DIRECTORY */
    case 0x00801814: { /* DMA_UNSET_PAGE_DIRECTORY */
        bool set = cmd == 0x00801813;
        if (len != (set ? 32 : 8)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        uint32_t handle = ldl_le_p(p + (set ? 16 : 0));
        GspObject* obj = rm_lookup(g, ldl_le_p(input), handle);
        if (!obj || obj->type != 0x90f1 || obj->parent != (uint32_t)ldl_le_p(input + 4)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        GspAddressSpace* va = obj->va;
        uint64_t root = set ? ldq_le_p(p) : 0;
        /* Two top-level entries, in local FB, affecting all channels.
         * The kernel driver populates the RM-managed part of the tree. */
        if (set && (!root || (root & 4095) || root > gb100_fb_size(dev) - GSP_PAGE_SIZE ||
                    ldl_le_p(p + 8) != 2 || ldl_le_p(p + 12) != 8)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        va->external = root;
        qemu_log_mask(CPU_LOG_GB100, "gb100 directory va=%#x root=%#" PRIx64 " external=%u\n",
                      handle, gsp_pdb(va), set);
        break;
    }
    case 0x90f10106: /* VASPACE_COPY_SERVER_RESERVED_PDES */
    case 0x20800a9f: /* COPY_RESERVED_SPLIT_GVASPACE_PDES_TO_SERVER */
        if (len != sizeof(g->reserved) || (uint32_t)ldl_le_p(p + 32) > 6) {
            return NV_ERR_NOT_SUPPORTED;
        }
        GspObject* obj = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (obj && obj->type == 0x90f1 && ldl_le_p(p + 32) && p[60] == 56) {
            obj->va->internal = ldq_le_p(p + 40);
            GspObject* device = rm_lookup(g, obj->client, obj->parent);
            if (device && device->type == 0x80) {
                rm_bind_va(device, obj->va);
            }
        }
        memcpy(g->reserved, p, len);
        break;
    case 0x2080017e: /* GPU_GET_VMMU_SEGMENT_SIZE */
        if (len != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stq_le_p(p, 64u << 20);
        break;
    case 0x20800a6c: /* L2 invalidate/evict, synchronous uncached accesses */
        if (len != 4) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x20800a88: /* INTERNAL_HSHUB_PEER_CONN_CONFIG */
        if (len != 12 || ldl_le_p(p) || ((ldl_le_p(p + 4) | ldl_le_p(p + 8)) & ~255u)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        g->peer_mask = (g->peer_mask | ldl_le_p(p + 8)) & ~ldl_le_p(p + 4);
        break;
    case 0x20800a71:   /* INTERNAL_BUS_SETUP_P2P_MAILBOX_LOCAL */
    case 0x20800a72: { /* INTERNAL_BUS_SETUP_P2P_MAILBOX_REMOTE */
        if (len != (cmd == 0x20800a71 ? 48 : 40) || (uint32_t)ldl_le_p(p) >= 8 ||
            (uint32_t)ldl_le_p(p + 4) >= 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        if (cmd == 0x20800a71) {
            unsigned id = ldl_le_p(p);
            g->peer_reverse[id] = ldl_le_p(p + 4);
            g->peer_domain[id] = ldq_le_p(p + 16);
            g->peer_mailbox[id] = ldq_le_p(p + 24);
        }
        break;
    }
    case 0x20800a73: { /* INTERNAL_BUS_DESTROY_P2P_MAILBOX */
        if (len != 8 || (uint32_t)ldl_le_p(p) >= 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        unsigned id = ldl_le_p(p);
        g->peer_mask &= ~(1u << id);
        g->peer_domain[id] = g->peer_mailbox[id] = 0;
        break;
    }
    case 0x20800a70: /* Flush with system memory barrier. DMA is synchronous. */
        if (len) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x20800a93: /* No NVLink clocks. */
    case 0x20800ab8: /* No additional PCIe peer capabilities. */
    case 0x2080182b: /* No chip-to-chip fabric. */
    case 0x20808162: /* R580 optional board predicate. */
    case 0x2080013f: /* No OEM data. */
    case 0x20802609: /* No NVSwitch module. */
    case 0x20803039: /* No links to synchronize on this endpoint. */
    case 0x20800ac7: /* No active or attached NVLink interfaces. */
    case 0x20800ac8:
    case 0x2080303b:
    case 0x20800a8f: /* No link speed to program. */
    case 0x20800a29: /* NVLink ALI disabled. */
    case 0x20800a1f: /* No optional GR capabilities. */
    case 0x208001b0: /* No additional context-switchable Falcon engines. */
    case 0x20800a41: /* No user-register mappings. */
    case 0x20800a87: /* No NVLink topology. */
    case 0x20800af3: /* No confidential computing. */
    case 0x20800a80: /* Static clocks. */
    case 0x20800aac: /* Single function, no C2C. */
    case 0x20800ab4: /* CCU mapping absent. */
        memset(p, 0, len);
        break;
    case 0x20800a40: /* INTERNAL_GET_DEVICE_INFO_TABLE */
        if (len != 24580) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        device_info(p);
        break;
    case 0x20801112: /* FIFO_GET_DEVICE_INFO_TABLE */
        if (len != 12 + 32 * layout->fifo_entry) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p + 4, 0, len - 4);
        fifo_info(p, layout->fifo_entry);
        break;
    case 0x20800a5c: { /* INTERNAL_INTR_GET_KERNEL_TABLE */
        unsigned categories = layout->intr_categories;
        if (len != layout->intr_size) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        stl_le_p(p, 6);
        stw_le_p(p + 4, 50); /* MC_ENGINE_IDX_GSP */
        stl_le_p(p + 12, GSP_MESSAGE_VECTOR);
        stl_le_p(p + 16, UINT32_MAX);
        engine_interrupt(p + 20, ENGINE_GR);
        stw_le_p(p + 36, 59); /* replayable faults */
        stl_le_p(p + 44, GSP_FAULT_VECTOR);
        stl_le_p(p + 48, GSP_FAULT_VECTOR);
        stw_le_p(p + 52, 60); /* access counters */
        stl_le_p(p + 60, GSP_ACCESS_VECTOR);
        stl_le_p(p + 64, GSP_ACCESS_VECTOR);
        engine_interrupt(p + 68, ENGINE_CE0);
        engine_interrupt(p + 84, ENGINE_CE1);
        for (unsigned i = 0; i < categories; i++) {
            stq_le_p(p + 2056 + i * 8, i == 5 ? 2 : 1);
        }
        break;
    }
    case 0x20800a61: /* INTERNAL_FIFO_GET_NUM_CHANNELS */
        if (len != 8 || (unsigned)ldl_le_p(p) >= ARRAY_SIZE(gb100_engines)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        stl_le_p(p + 4, 1024);
        break;
    case 0x20800afe: /* INTERNAL_INIT_USER_SHARED_DATA */
        if (len != 16 || (p[0] && !gsp_map_page(dev, ldq_le_p(p + 8), DMA_WRITE))) {
            return NV_ERR_NOT_SUPPORTED;
        }
        g->shared_page = p[0] ? ldq_le_p(p + 8) : 0;
        break;
    case 0x20800aff: /* INTERNAL_USER_SHARED_DATA_SET_DATA_POLL */
        if (len != 16) {
            return NV_ERR_NOT_SUPPORTED;
        }
        g->poll_mask = ldq_le_p(p);
        g->poll_ms = ldl_le_p(p + 8);
        break;
    case 0x20800301: { /* EVENT_SET_NOTIFICATION */
        GspObject* obj = rm_lookup(g, ldl_le_p(input), ldl_le_p(input + 4));
        if (len != 20 || !obj || obj->type != 0x2080) {
            return NV_ERR_NOT_SUPPORTED;
        }
        obj->event = ldl_le_p(p);
        obj->action = ldl_le_p(p + 4);
        break;
    }
    case 0x20801803: { /* BUS_GET_PCI_BAR_INFO */
        const uint64_t sizes[] = {pci_bar_size(dev, 0), pci_bar_size(dev, 1), pci_bar_size(dev, 3)};
        if (len != 200) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        stl_le_p(p, ARRAY_SIZE(sizes));
        for (unsigned i = 0; i < ARRAY_SIZE(sizes); i++) {
            uint8_t* bar = p + 8 + 24 * i;
            stl_le_p(bar + 4, sizes[i] >> 20);
            stq_le_p(bar + 8, sizes[i]);
            stq_le_p(bar + 16, g->bars[i]);
        }
        break;
    }
    case 0x20800a1c: /* INTERNAL_MEMSYS_GET_STATIC_CONFIG */
        if (len != 40) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, len);
        p[3] = p[4] = 1; /* disable compression */
        p[16] = 1;       /* one memory partition */
        stl_le_p(p + 20, 65536);
        stl_le_p(p + 24, 16);
        stl_le_p(p + 28, 0x14);
        stl_le_p(p + 32, 1);
        stl_le_p(p + 36, 1);
        break;
    case 0x20800a36: /* INTERNAL_GPU_GET_CHIP_INFO */
        if (len != 88) {
            return NV_ERR_NOT_SUPPORTED;
        }
        memset(p, 0, 24);
        stl_le_p(p + 12, ldl_le_p(dev->config));
        stl_le_p(p + 16, ldl_le_p(dev->config + 0x2c));
        stl_le_p(p + 20, dev->config[8]);
        memset(p + 24, 0xff, 64);
        stl_le_p(p + 24 + 1 * 4, 0x400000);
        stl_le_p(p + 24 + 2 * 4, 0x9000);
        stl_le_p(p + 24 + 3 * 4, 0);
        stl_le_p(p + 24 + 4 * 4, 0x810000);
        break;
    default:
        return NV_ERR_NOT_SUPPORTED;
    }
    stl_le_p(input + 12, 0);
    return 0;
}

uint32_t gsp_rm_rpc(PCIDevice* dev, Gsp* g, uint32_t function, uint8_t* data, unsigned len) {
    if (!g->abi && function != RPC_SET_GUEST_SYSTEM_INFO) {
        return NV_ERR_NOT_SUPPORTED;
    }
    switch (function) {
    case RPC_UPDATE_BAR_PDE:
        if (len == 24) {
            unsigned bar = ldl_le_p(data);
            uint64_t pde = ldq_le_p(data + 8), shift = ldq_le_p(data + 16);
            if (bar < 2 && shift < 64) {
                g->pde[bar] = pde;
                g->shift[bar] = shift;
                return 0;
            }
        }
        break;
    case RPC_UNLOAD:
        if (len == 8) {
            g->active = false;
            g->suspended = true;
            return 0;
        }
        break;
    case RPC_ALLOC_MEMORY:
        return rm_alloc_memory(dev, g, data, len);
    case RPC_RM_ALLOC:
        return rm_allocate(dev, g, data, len, g->abi->layout);
    case RPC_DUP_OBJECT:
        return rm_duplicate(g, data, len);
    case RPC_FREE:
        return rm_release(g, data, len);
    case RPC_RM_CONTROL:
        return control(dev, g, data, len);
    case RPC_SET_GUEST_SYSTEM_INFO:
        if (len == 792) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 guest vgx=%u.%u driver=%.24s\n",
                          ldl_le_p(data), ldl_le_p(data + 4), data + 24);
            if (g->abi) {
                return NV_ERR_NOT_SUPPORTED;
            }
            for (unsigned i = 0; i < ARRAY_SIZE(rpc_interfaces); i++) {
                const GspAbi* abi = &rpc_interfaces[i];
                if (abi->major == (uint32_t)ldl_le_p(data) &&
                    abi->minor == (uint32_t)ldl_le_p(data + 4)) {
                    g->abi = abi;
                    g->extended = false;
                    return 0;
                }
            }
            qemu_log_mask(CPU_LOG_GB100, "gb100 unsupported VGX %u.%u\n",
                          ldl_le_p(data), ldl_le_p(data + 4));
        } else {
            qemu_log_mask(CPU_LOG_GB100, "gb100 invalid system info bytes=%u expected=792\n", len);
        }
        break;
    case RPC_SET_GUEST_SYSTEM_INFO_EXT:
        if (g->abi->size && !g->extended && len == 268) {
            g->extended = true;
            return 0;
        }
        break;
    case RPC_INIT_TRACE_BUFFER:
        /* R620 registers a second crash buffer for LibOS. The model
         * produces no firmware crash records. Check both DMA ranges. */
        if (len == 16 * g->abi->layout->trace_buffers) {
            for (unsigned i = 0; i < len; i += 16) {
                uint64_t addr = ldq_le_p(data + i);
                uint32_t size = ldl_le_p(data + i + 8);
                if (!addr || (addr & 4095) || !size || !pci_dma_map(dev, addr, size, DMA_WRITE)) {
                    return NV_ERR_NOT_SUPPORTED;
                }
            }
            return 0;
        }
        break;
    case RPC_GET_GSP_STATIC_INFO:
        if (g->abi->size && len == g->abi->size) {
            static_info(dev, g->abi, data);
            return 0;
        }
        break;
    }
    return NV_ERR_NOT_SUPPORTED;
}
