/* GB100 firmware interface. Model the CPU-visible RM protocol, using
 * the open kernel driver's GSP_FMC_BOOT_PARAMS, LibOS and msgq layouts. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/emu-utils.h"
#include "gsp.h"
#include <zlib.h>

enum {
    RPC_GSP_SET_SYSTEM_INFO = 72,
    RPC_SET_REGISTRY = 73,
    EVENT_GSP_INIT_DONE = 0x1001,
    EVENT_POST = 0x1003,
    RPC_VERSION = 0x03000000,
    RPC_SIGNATURE = 0x43505256,
    NVDM_RM_RPC = 0x25,
    NVDM_GMCAPI = 0x26,
    ELEMENT_HEADER = 48,
    MCTP_HEADER = 24,
    RPC_HEADER = 32,
    RING_SIZE = GSP_RING_PAGES * GSP_PAGE_SIZE,
    SLOTS = GSP_RING_PAGES - 1,
    WRITE_PTR = 16,
    READ_PTR = 32,
};

uint8_t* gsp_map_page(PCIDevice* dev, uint64_t addr, DMAAccess access) {
    if (!addr || (addr & (GSP_PAGE_SIZE - 1))) {
        return NULL;
    }
    return pci_dma_map(dev, addr, GSP_PAGE_SIZE, access);
}

/* RM supplies the .fwimage section, not its enclosing ELF file. The
 * three radix levels use 512 little-endian addresses per page. */
static bool image(PCIDevice* dev, uint64_t root, uint64_t bytes) {
    if (!bytes || bytes > 256u * 1024 * 1024) {
        return false;
    }
    const uint8_t* l0 = gsp_map_page(dev, root, DMA_READ);
    const uint8_t* l1 = l0 ? gsp_map_page(dev, ldq_le_p(l0), DMA_READ) : NULL;
    uint32_t crc = 0;
    if (!l1) {
        return false;
    }
    for (unsigned j = 0; bytes; j++) {
        const uint8_t* l2 = gsp_map_page(dev, ldq_le_p(l1 + j * 8), DMA_READ);
        if (!l2) {
            return false;
        }
        for (unsigned k = 0; k < 512 && bytes; k++) {
            const uint8_t* data = gsp_map_page(dev, ldq_le_p(l2 + k * 8), DMA_READ);
            unsigned n = MIN(GSP_PAGE_SIZE, bytes);
            if (!data) {
                return false;
            }
            if (qemu_loglevel_mask(CPU_LOG_GB100)) {
                crc = crc32(crc, data, n);
            }
            bytes -= n;
        }
    }
    qemu_log_mask(CPU_LOG_GB100, "gb100 GSP .fwimage crc32=%08x\n", crc);
    return true;
}

static bool queues(PCIDevice* dev, Gsp* g, uint64_t address) {
    const uint8_t* a = gsp_map_page(dev, address, DMA_READ);
    if (!a) {
        return false;
    }
    unsigned pages = g->mctp ? GSP_STATUS_PAGES : GSP_RING_PAGES;
    const uint8_t* offsets = a + (g->mctp ? 32 : 16);
    if (g->mctp) {
        /* GSP_ARGUMENTS_CACHED contains the msgq v2 initialization
         * record. Only the unencrypted 4 KiB element format is modeled. */
        if (ldl_le_p(a) != 0x20505347 || lduw_le_p(a + 4) < 80 ||
            ldq_le_p(a + 16) || ldl_le_p(a + 48) != MCTP_HEADER ||
            ldl_le_p(a + 52) != GSP_PAGE_SIZE || ldl_le_p(a + 56) != sizeof(g->message) ||
            ldl_le_p(a + 60) != 4 || ldl_le_p(a + 64) != 12) {
            return false;
        }
    }
    if (ldl_le_p(a + (g->mctp ? 68 : 8)) != 1 + GSP_RING_PAGES + pages ||
        ldq_le_p(offsets) != GSP_PAGE_SIZE || ldq_le_p(offsets + 8) != GSP_PAGE_SIZE + RING_SIZE) {
        return false;
    }
    const uint8_t* table = gsp_map_page(dev, ldq_le_p(a + (g->mctp ? 24 : 0)), DMA_READ);
    if (!table) {
        return false;
    }
    for (unsigned i = 0; i < GSP_RING_PAGES; i++) {
        g->command[i] = ldq_le_p(table + 8 * (1 + i));
    }
    for (unsigned i = 0; i < pages; i++) {
        g->status[i] = ldq_le_p(table + 8 * (1 + GSP_RING_PAGES + i));
    }
    const uint8_t* cmd = gsp_map_page(dev, g->command[0], DMA_READ);
    uint8_t* stat = gsp_map_page(dev, g->status[0], DMA_WRITE);
    if (!cmd || !stat || cmd == stat || ldl_le_p(cmd + 4) != RING_SIZE ||
        ldl_le_p(cmd + 8) != GSP_PAGE_SIZE || ldl_le_p(cmd + 12) != SLOTS) {
        return false;
    }
    if (g->mctp) {
        if (ldl_le_p(cmd) != 2 || ldl_le_p(cmd + 16) != GSP_PAGE_SIZE) {
            return false;
        }
        memcpy(stat, cmd, 32);
        stl_le_p(stat + 4, pages * GSP_PAGE_SIZE);
        stl_le_p(stat + 12, pages - 1);
        return true;
    }
    /* The original rings use SWAP_RX. Each side writes its own backing
     * pages, including the consumer index for the opposite ring. */
    if (ldl_le_p(cmd) || ldl_le_p(cmd + 20) != 1 ||
        ldl_le_p(cmd + 24) != READ_PTR || ldl_le_p(cmd + 28) != GSP_PAGE_SIZE) {
        return false;
    }
    memcpy(stat, cmd, READ_PTR);
    stl_le_p(stat + WRITE_PTR, 0);
    stl_le_p(stat + READ_PTR, 0);
    return true;
}

static uint32_t checksum(const uint8_t* p, unsigned bytes) {
    uint32_t sum = 0;
    for (unsigned i = 0; i < ROUND_UP(bytes, 8); i += 4) {
        sum ^= ldl_le_p(p + i);
    }
    return sum;
}

/* Both transports use page-sized slots. The original protocol exchanges
 * wrapped indices in shared memory. Msgq v2 uses monotonic 32-bit MMIO
 * counters and can fill every slot, including the last one. */
static bool send_message(PCIDevice* dev, Gsp* g, unsigned bytes) {
    if (!bytes || bytes > sizeof(g->message)) {
        return false;
    }
    unsigned slots = g->mctp ? GSP_STATUS_PAGES - 1 : SLOTS;
    unsigned count = DIV_ROUND_UP(bytes, GSP_PAGE_SIZE);
    uint8_t* header = NULL;
    if (g->mctp) {
        if (count > slots || g->write - g->msg_tail > slots - count) {
            return false;
        }
    } else {
        const uint8_t* cmd = gsp_map_page(dev, g->command[0], DMA_READ);
        header = gsp_map_page(dev, g->status[0], DMA_WRITE);
        if (!cmd || !header) {
            return false;
        }
        unsigned read = ldl_le_p(cmd + READ_PTR);
        if (read >= slots || count > (read + slots - g->write - 1) % slots) {
            return false;
        }
    }
    for (unsigned i = 0; i < count; i++) {
        unsigned slot = (g->write + i) % slots;
        uint8_t* dst = gsp_map_page(dev, g->status[1 + slot], DMA_WRITE);
        if (!dst) {
            return false;
        }
        unsigned n = MIN(bytes, GSP_PAGE_SIZE);
        memcpy(dst, g->message + i * GSP_PAGE_SIZE, ROUND_UP(n, 8));
        bytes -= n;
    }
    g->write += count;
    if (header) {
        g->write %= slots;
        stl_le_p(header + WRITE_PTR, g->write);
    }
    return true;
}

static bool respond(PCIDevice* dev, Gsp* g, uint32_t function, uint32_t sequence,
                    unsigned len, uint32_t result) {
    uint8_t* p = g->message;
    unsigned offset = g->mctp ? MCTP_HEADER : ELEMENT_HEADER;
    uint8_t* rpc = p + offset;
    uint8_t* payload = rpc + RPC_HEADER;
    unsigned bytes = offset + RPC_HEADER + len;
    memset(rpc, 0, RPC_HEADER);
    stl_le_p(rpc, RPC_VERSION);
    stl_le_p(rpc + 4, RPC_SIGNATURE);
    stl_le_p(rpc + 8, RPC_HEADER + len);
    stl_le_p(rpc + 12, function);
    stl_le_p(rpc + 16, result);
    stl_le_p(rpc + 24, sequence);
    memset(p + bytes, 0, ROUND_UP(bytes, 8) - bytes);
    if (g->mctp) {
        stl_le_p(p + 4, bytes);
        stl_le_p(p + 16, RPC_HEADER + len);
    } else {
        memset(p, 0, ELEMENT_HEADER);
        stl_le_p(p + 36, g->tx_seq++);
        stl_le_p(p + 40, DIV_ROUND_UP(bytes, GSP_PAGE_SIZE));
        stl_le_p(p + 32, checksum(p, bytes));
    }
    if (function == RPC_RM_ALLOC && len == 32) {
        bytes += MIN((uint32_t)ldl_le_p(payload + 20), GSP_PAGE_SIZE - bytes);
    }
    qemu_log_mask(CPU_LOG_GB100, "gb100 reply fn=%#x seq=%u result=%#x\n",
                  function, sequence, result);
    return send_message(dev, g, bytes);
}

/* R620 binds an RM event to a client callback. POST_EVENT has no
 * request sequence and carries the callback handles, never a host
 * pointer. Only the signal is sent here. The event itself is in RAM. */
bool gsp_post_event(PCIDevice* dev, Gsp* g, uint32_t client, uint32_t handle) {
    if (!g->active || g->suspended || !g->mctp) {
        return false;
    }
    uint8_t* p = g->message;
    memset(p, 0, MCTP_HEADER + RPC_HEADER + 32);
    stl_le_p(p, 0x4d435450);
    stl_le_p(p + 8, 0xc0000001);
    stl_le_p(p + 12, (NVDM_RM_RPC << 24) | 0x10de7e);
    p += MCTP_HEADER + RPC_HEADER;
    stl_le_p(p, client);
    stl_le_p(p + 4, handle);
    return respond(dev, g, EVENT_POST, 0, 32, 0);
}

bool gsp_control_length(const uint8_t* data, unsigned size, uint32_t* length) {
    if (size < RM_CONTROL_HEADER) {
        return false;
    }
    *length = ldl_le_p(data + 16);
    return true;
}

/* The R620 SM order table exceeds one 16-page message. Assemble the
 * two records before executing the control, then split the result on
 * the same boundary. Each response has its own request sequence. */
static bool control_record(PCIDevice* dev, Gsp* g, unsigned fn, uint32_t seq,
                           uint8_t* data, unsigned len) {
    const unsigned limit = sizeof(g->message) - MCTP_HEADER - RPC_HEADER;
    if (!g->control) {
        if (fn != RPC_RM_CONTROL || len != limit) {
            return false;
        }
        uint32_t params;
        if (!gsp_control_length(data, len, &params) || params <= limit - RM_CONTROL_HEADER ||
            params > 2 * limit - RM_CONTROL_HEADER) {
            return false;
        }
        g->control_size = RM_CONTROL_HEADER + params;
        g->control_seq = seq;
        g->control = malloc(g->control_size);
        if (!g->control) {
            return false;
        }
        memcpy(g->control, data, len);
        return true;
    }
    if (fn != RPC_CONTINUATION || seq != g->control_seq + 1 || len != g->control_size - limit) {
        return false;
    }
    uint8_t* control = g->control;
    g->control = NULL;
    memcpy(control + limit, data, len);
    uint32_t rc = gsp_rm_rpc(dev, g, RPC_RM_CONTROL, control, g->control_size);
    memcpy(data, control, limit);
    bool ok = respond(dev, g, RPC_RM_CONTROL, g->control_seq, limit, rc);
    memcpy(data, control + limit, len);
    free(control);
    return ok && respond(dev, g, RPC_CONTINUATION, seq, len, rc);
}

static bool handle_rpc(PCIDevice* dev, Gsp* g, uint8_t* rpc, unsigned size) {
    uint32_t length = ldl_le_p(rpc + 8), function = ldl_le_p(rpc + 12);
    if (length < RPC_HEADER || length > size || ldl_le_p(rpc) != RPC_VERSION ||
        ldl_le_p(rpc + 4) != RPC_SIGNATURE) {
        return false;
    }
    uint8_t* data = rpc + RPC_HEADER;
    if (g->have_system && g->have_registry) {
        unsigned len = length - RPC_HEADER;
        uint32_t seq = ldl_le_p(rpc + 24);
        uint32_t params;
        bool split = function == RPC_RM_CONTROL && gsp_control_length(data, len, &params) &&
                     params > len - RM_CONTROL_HEADER;
        if (g->mctp && (g->control || split)) {
            return control_record(dev, g, function, seq, data, len);
        }
        uint32_t result = gsp_rm_rpc(dev, g, function, data, len);
        return respond(dev, g, function, seq, len, result);
    }
    if (g->mctp) {
        return false;
    }
    if (function == RPC_GSP_SET_SYSTEM_INFO && length >= RPC_HEADER + 100) {
        for (unsigned i = 0; i < 3; i++) {
            g->bars[i] = ldq_le_p(data + i * 8);
        }
        g->have_system = true;
    } else if (function == RPC_SET_REGISTRY && length >= RPC_HEADER + 8) {
        if ((unsigned)ldl_le_p(data) != length - RPC_HEADER) {
            return false;
        }
        g->settings = ldl_le_p(data + 4);
        g->have_registry = true;
    } else {
        return false;
    }
    return true;
}

/* A GMCAPI request carries the maximum reply size. Preserve the
 * command ID and 64-bit sequence, and return only the output payload. */
static bool handle_gmc(PCIDevice* dev, Gsp* g, uint8_t* msg, unsigned size) {
    enum { GMC_HEADER = 40,
           GMC_INIT = 0x10001,
           GMC_SUSPEND = 0x10004 };
    uint32_t cmd = ldl_le_p(msg), len = ldl_le_p(msg + 4), max = ldl_le_p(msg + 16);
    qemu_log_mask(CPU_LOG_GB100, "gb100 GMCAPI cmd=%#x bytes=%u max=%u\n", cmd, len, max);
    if (size < GMC_HEADER || len != size - GMC_HEADER || cmd >> 24) {
        return false;
    }
    unsigned reply = 0;
    uint32_t status = NV_ERR_NOT_SUPPORTED;
    if (cmd == GMC_INIT && !g->abi) {
        reply = gsp_rm_init(dev, g, msg + GMC_HEADER, len, max);
        if (!reply) {
            return false;
        }
        status = 0;
    } else if (cmd == GMC_SUSPEND && len == 8 && g->abi) {
        g->active = false;
        g->suspended = true;
        return true;
    }
    stl_le_p(msg, cmd | 0x01000000);
    stl_le_p(msg + 4, reply);
    stl_le_p(msg + 16, status);
    stl_le_p(g->message + 4, MCTP_HEADER + GMC_HEADER + reply);
    stl_le_p(g->message + 16, GMC_HEADER + reply);
    return send_message(dev, g, MCTP_HEADER + GMC_HEADER + reply);
}

static bool receive(PCIDevice* dev, Gsp* g) {
    uint8_t* stat = NULL;
    unsigned pending = g->cmd_head - g->read;
    if (!g->mctp) {
        const uint8_t* header = gsp_map_page(dev, g->command[0], DMA_READ);
        stat = gsp_map_page(dev, g->status[0], DMA_WRITE);
        if (!header || !stat || (unsigned)ldl_le_p(header + WRITE_PTR) >= SLOTS) {
            return false;
        }
        pending = (ldl_le_p(header + WRITE_PTR) + SLOTS - g->read) % SLOTS;
    }
    if (pending > SLOTS) {
        return false;
    }
    while (pending) {
        const uint8_t* p = gsp_map_page(dev, g->command[1 + g->read % SLOTS], DMA_READ);
        if (!p) {
            return false;
        }
        unsigned count, size, offset, type = NVDM_RM_RPC;
        if (g->mctp) {
            offset = MCTP_HEADER;
            size = ldl_le_p(p + 16);
            type = p[15];
            if (ldl_le_p(p) != 0x4d435450 || ldl_le_p(p + 8) != 0xc0000001 ||
                (ldl_le_p(p + 12) & 0xffffff) != 0x10de7e || size > sizeof(g->message) - offset ||
                (uint32_t)ldl_le_p(p + 4) != offset + size ||
                (type != NVDM_RM_RPC && type != NVDM_GMCAPI)) {
                return false;
            }
            count = DIV_ROUND_UP(offset + size, GSP_PAGE_SIZE);
        } else {
            offset = ELEMENT_HEADER;
            count = ldl_le_p(p + 40);
            size = ldl_le_p(p + offset + 8);
            if (ldl_le_p(p + 36) != g->rx_seq) {
                return false;
            }
        }
        if (!count || count > pending || count > sizeof(g->message) / GSP_PAGE_SIZE ||
            size < RPC_HEADER || size > count * GSP_PAGE_SIZE - offset) {
            return false;
        }
        /* ALLOC appends parameters beyond its checksummed RPC header. */
        memcpy(g->message, p, GSP_PAGE_SIZE);
        for (unsigned i = 1; i < count; i++) {
            const uint8_t* part = gsp_map_page(dev, g->command[1 + (g->read + i) % SLOTS], DMA_READ);
            if (!part) {
                return false;
            }
            memcpy(g->message + i * GSP_PAGE_SIZE, part, GSP_PAGE_SIZE);
        }
        if (!g->mctp && checksum(g->message, offset + size)) {
            return false;
        }
        uint8_t* msg = g->message + offset;
        if (type == NVDM_GMCAPI) {
            if (g->control || !handle_gmc(dev, g, msg, size)) {
                return false;
            }
        } else {
            qemu_log_mask(CPU_LOG_GB100, "gb100 request fn=%#x pages=%u bytes=%u\n",
                          ldl_le_p(msg + 12), count, size);
            if (!handle_rpc(dev, g, msg, size)) {
                return false;
            }
        }
        if (g->suspended && count != pending) {
            return false;
        }
        pending -= count;
        g->read += count;
        if (stat) {
            g->rx_seq++;
            g->read %= SLOTS;
            stl_le_p(stat + READ_PTR, g->read);
        }
    }
    return true;
}

static bool service_queue(PCIDevice* dev, Gsp* g) {
    bool ready = g->have_system && g->have_registry;
    if (!receive(dev, g)) {
        return false;
    }
    if (!g->mctp && !ready && g->have_system && g->have_registry) {
        return respond(dev, g, EVENT_GSP_INIT_DONE, 0, 0, 0);
    }
    return true;
}

void gsp_reset(Gsp* g) {
    free(g->control);
    gsp_free_objects(g);
    memset(g, 0, sizeof(*g));
    for (unsigned i = 0; i < ARRAY_SIZE(g->access); i++) {
        g->access[i].config = GSP_ACCESS_CONFIG_RESET;
    }
}

bool gsp_boot(PCIDevice* dev, Gsp* g, uint64_t boot) {
    gsp_reset(g);
    const uint8_t* args = gsp_map_page(dev, boot, DMA_READ);
    if (!args) {
        return false;
    }
    /* The tagged GSP_FMC_BOOT_PARAMS layout separates the descriptor
     * and LibOS argument pointers with reserved space. Both layouts
     * describe the same system-memory WPR metadata and region list. */
    bool tagged = ldl_le_p(args) == 0x20434d46; /* "FMC " */
    g->mctp = tagged;
    const uint8_t* desc = args + (tagged ? 64 : 8);
    const uint8_t* libos = args + (tagged ? 128 : 40);
    qemu_log_mask(CPU_LOG_GB100, "gb100 GSP boot tagged=%u target=%u size=%u flags=%#x regions=%u\n",
                  tagged, ldl_le_p(desc), ldl_le_p(desc + 4), desc[28], ldl_le_p(libos));
    if ((tagged && lduw_le_p(args + 4) != 256) ||
        ldl_le_p(desc) != 1 || ldl_le_p(desc + 4) != 256 ||
        !desc[28] || ldl_le_p(libos) != 2) {
        return false;
    }
    const uint8_t* meta = gsp_map_page(dev, ldq_le_p(desc + 8), DMA_READ);
    const uint8_t* regions = gsp_map_page(dev, ldq_le_p(libos + 8), DMA_READ);
    if (meta) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 GSP metadata version=%" PRIu64 " bytes=%" PRIu64 "\n",
                      ldq_le_p(meta + 8), ldq_le_p(meta + 24));
    }
    if (!meta || !regions || ldq_le_p(meta) != UINT64_C(0xdc3aae21371a60b3) ||
        ldq_le_p(meta + 8) != 1 || !image(dev, ldq_le_p(meta + 16), ldq_le_p(meta + 24))) {
        return false;
    }
    for (unsigned off = 0; off < GSP_PAGE_SIZE; off += 32) {
        const uint8_t* r = regions + off;
        if (ldq_le_p(r) == UINT64_C(0x524d41524753)) { /* RMARGS */
            unsigned minimum = tagged ? 80 : 32;
            g->active = r[24] == 1 && r[25] == 1 && ldq_le_p(r + 16) >= minimum &&
                        queues(dev, g, ldq_le_p(r + 8)) && service_queue(dev, g);
            break;
        }
    }
    return g->active;
}

void gsp_doorbell(PCIDevice* dev, Gsp* g) {
    if (g->active && !service_queue(dev, g)) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 invalid or inaccessible GSP queue\n");
        g->active = false;
        if (qemu_loglevel_mask(CPU_LOG_GB100)) {
            fflush(logfile);
        }
    }
}
