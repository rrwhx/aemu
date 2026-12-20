/* NVMe 1.4 controller. Commands are fetched from guest submission
 * queues in round-robin order. The single machine thread finishes each
 * command before posting its completion, except for async event requests. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "ctrl.h"
#include "hw/core/ioport.h"

enum {
    NVME_VERSION = 0x10400,
    PAGE_BYTES = 4096,
    MAX_DEPTH = 1024,
    SQE_BYTES = 64,
    CQE_BYTES = 16,
    MDTS = 8,
    MAX_XFER = PAGE_BYTES << MDTS,
    REG_CAP = 0,
    REG_VS = 8,
    REG_INTMS = 0x0c,
    REG_INTMC = 0x10,
    REG_CC = 0x14,
    REG_CSTS = 0x1c,
    REG_AQA = 0x24,
    REG_ASQ = 0x28,
    REG_ACQ = 0x30,
    REG_DB = 0x1000,
    CC_EN = 1,
    CC_SHN = 3 << 14,
    CSTS_RDY = 1,
    CSTS_CFS = 2,
    CSTS_SHST = 3 << 2,
    CSTS_SHST_COMPLETE = 2 << 2,
    COMPOSITE_TEMP = 300,
    WARNING_TEMP = 343,
    CRITICAL_TEMP = 353,
    SMART_TEMP_WARNING = 1 << 1,
};

enum {
    ADMIN_DELETE_SQ = 0x00,
    ADMIN_CREATE_SQ = 0x01,
    ADMIN_GET_LOG = 0x02,
    ADMIN_DELETE_CQ = 0x04,
    ADMIN_CREATE_CQ = 0x05,
    ADMIN_IDENTIFY = 0x06,
    ADMIN_ABORT = 0x08,
    ADMIN_SET_FEATURES = 0x09,
    ADMIN_GET_FEATURES = 0x0a,
    ADMIN_ASYNC_EVENT = 0x0c,
    IO_FLUSH = 0,
    IO_WRITE = 1,
    IO_READ = 2,
    IO_COMPARE = 5,
    IO_WRITE_ZEROES = 8,
    IO_FUA = 1u << 30,
};

enum {
    SC_SUCCESS = 0,
    SC_BAD_OPCODE = 1,
    SC_BAD_FIELD = 2,
    SC_CID_CONFLICT = 3,
    SC_DMA = 4,
    SC_INTERNAL = 6,
    SC_ABORTED = 7,
    SC_BAD_NS = 0xb,
    SC_CMD_SEQ = 0xc,
    SC_BAD_SEGMENT = 0xd,
    SC_SGL_COUNT = 0xe,
    SC_SGL_LENGTH = 0xf,
    SC_SGL_TYPE = 0x11,
    SC_PRP_OFFSET = 0x13,
    SC_LBA_RANGE = 0x80,
    SC_BAD_CQ = 0x100,
    SC_BAD_QID = 0x101,
    SC_BAD_SIZE = 0x102,
    SC_AER_LIMIT = 0x105,
    SC_BAD_VECTOR = 0x108,
    SC_BAD_LOG = 0x109,
    SC_BAD_DELETE = 0x10c,
    SC_NOT_SAVABLE = 0x10d,
    SC_READ_ONLY = 0x182,
    SC_WRITE_FAULT = 0x280,
    SC_READ_ERROR = 0x281,
    SC_COMPARE_FAILED = 0x285,
    SC_DNR = 0x4000,
    DEFER_COMPLETION = 0xffff,
};

typedef struct NvmeCmd {
    uint8_t opcode, flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13;
} NvmeCmd;

/* Map the complete payload before issuing any disk access. */
typedef struct NvmeBuffer {
    struct iovec iov[1 + (1 << MDTS)];
    unsigned count;
} NvmeBuffer;

static unsigned add_buffer(NvmeCtrl* s, NvmeBuffer* b, uint64_t addr, unsigned bytes,
                           DMAAccess access) {
    if (b->count >= ARRAY_SIZE(b->iov)) {
        return SC_SGL_COUNT;
    }
    uint8_t* p = dma_map(s->dma, addr, bytes, access);
    if (!p) {
        return SC_DMA;
    }
    b->iov[b->count++] = (struct iovec){.iov_base = p, .iov_len = bytes};
    return SC_SUCCESS;
}

/* PRP1 can start inside a page. PRP2 is a data page for one remaining page,
 * otherwise a pointer into a page list. Only the first list may have an offset. */
static unsigned map_prps(NvmeCtrl* s, const NvmeCmd* cmd, NvmeBuffer* b, unsigned bytes,
                         DMAAccess access) {
    if (cmd->prp1 & 3) {
        return SC_PRP_OFFSET;
    }

    uint64_t addr = cmd->prp1, list = cmd->prp2;
    b->count = 0;
    while (bytes) {
        unsigned n = MIN(bytes, PAGE_BYTES - (unsigned)(addr & (PAGE_BYTES - 1)));
        unsigned status = add_buffer(s, b, addr, n, access);
        if (status) {
            return status;
        }
        bytes -= n;
        if (!bytes) {
            break;
        }
        if (b->count == 1 && bytes <= PAGE_BYTES) {
            addr = cmd->prp2;
        } else {
            if (list & 7) {
                return SC_PRP_OFFSET;
            }
            const uint8_t* p = dma_map(s->dma, list, 8, DMA_READ);
            if (!p) {
                return SC_DMA;
            }
            addr = ldq_le_p(p);
            if ((list & (PAGE_BYTES - 1)) == PAGE_BYTES - 8 && bytes > PAGE_BYTES) {
                /* The last entry links to another list. Consume its first
                 * entry now, so each iteration always makes progress. */
                if (addr & (PAGE_BYTES - 1)) {
                    return SC_PRP_OFFSET;
                }
                list = addr;
                p = dma_map(s->dma, list, 8, DMA_READ);
                if (!p) {
                    return SC_DMA;
                }
                addr = ldq_le_p(p);
            }
            list += 8;
        }
        if (addr & (PAGE_BYTES - 1)) {
            return SC_PRP_OFFSET;
        }
    }
    return SC_SUCCESS;
}

/* One data block or a chain of SGL segments. Only the final descriptor
 * can link to another segment. Bound the walk even for an empty cycle. */
static unsigned map_sgl(NvmeCtrl* s, const NvmeCmd* cmd, NvmeBuffer* b, unsigned bytes,
                        DMAAccess access) {
    uint64_t addr = cmd->prp1;
    uint32_t length = cmd->prp2;
    uint8_t type = cmd->prp2 >> 56;
    const uint8_t* next = NULL;
    unsigned left = 0;
    bool last = false;

    b->count = 0;
    for (unsigned i = 0; i < 2 * ARRAY_SIZE(b->iov); ++i) {
        if (!type) {
            if (!length || length > bytes) {
                return SC_SGL_LENGTH;
            }
            unsigned status = add_buffer(s, b, addr, length, access);
            if (status) {
                return status;
            }
            bytes -= length;
        } else if (type == 0x20 || type == 0x30) {
            if (last || left || !length || (length & 15) || (addr & 3)) {
                return SC_BAD_SEGMENT;
            }
            left = length / 16;
            if (left > ARRAY_SIZE(b->iov)) {
                return SC_SGL_COUNT;
            }
            last = type == 0x30;
            next = dma_map(s->dma, addr, length, DMA_READ);
            if (!next) {
                return SC_DMA;
            }
        } else {
            return SC_SGL_TYPE;
        }
        if (!left) {
            return bytes ? SC_SGL_LENGTH : SC_SUCCESS;
        }
        addr = ldq_le_p(next);
        length = ldl_le_p(next + 8);
        type = next[15];
        next += 16;
        left--;
    }
    return SC_SGL_COUNT;
}

static unsigned copy_to_guest(NvmeCtrl* s, const NvmeCmd* cmd, const uint8_t* data, unsigned bytes) {
    NvmeBuffer b;
    unsigned status = map_prps(s, cmd, &b, bytes, DMA_WRITE);
    if (!status) {
        for (unsigned i = 0; i < b.count; i++) {
            memcpy(b.iov[i].iov_base, data, b.iov[i].iov_len);
            data += b.iov[i].iov_len;
        }
    }
    return status;
}

static unsigned compare(NvmeCtrl* s, const NvmeBuffer* b, uint64_t offset) {
    uint8_t data[PAGE_BYTES];
    uint32_t done = 0;
    for (unsigned i = 0; i < b->count; i++) {
        const uint8_t* in = b->iov[i].iov_base;
        size_t bytes = b->iov[i].iov_len;
        while (bytes) {
            struct iovec io = {.iov_base = data, .iov_len = MIN(bytes, sizeof(data))};
            if (!block_transfer(s->disk, &io, 1, offset + done, false, &done)) {
                return SC_READ_ERROR;
            }
            if (memcmp(data, in, io.iov_len)) {
                return SC_COMPARE_FAILED;
            }
            bytes -= io.iov_len;
            in += io.iov_len;
        }
    }
    return SC_SUCCESS;
}

static unsigned io_command(NvmeCtrl* s, const NvmeCmd* cmd) {
    if (cmd->nsid != 1 && !(cmd->opcode == IO_FLUSH && cmd->nsid == UINT32_MAX)) {
        return SC_BAD_NS;
    }
    switch (cmd->opcode) {
    case IO_FLUSH:
        return s->readonly || block_flush(s->disk) ? SC_SUCCESS : SC_WRITE_FAULT;
    case IO_WRITE:
    case IO_WRITE_ZEROES:
        if (s->readonly) {
            return SC_READ_ONLY;
        }
        break;
    case IO_READ:
    case IO_COMPARE:
        break;
    default:
        return SC_BAD_OPCODE;
    }

    uint64_t lba = cmd->cdw10 | ((uint64_t)cmd->cdw11 << 32);
    unsigned blocks = (cmd->cdw12 & 0xffff) + 1;
    if (lba >= s->blocks || blocks > s->blocks - lba) {
        return SC_LBA_RANGE;
    }
    uint64_t offset = lba * BLOCK_BYTES;
    unsigned bytes = blocks * BLOCK_BYTES;
    if (cmd->opcode == IO_WRITE_ZEROES) {
        if (!block_zero(s->disk, offset, bytes)) {
            return SC_WRITE_FAULT;
        }
    } else {
        NvmeBuffer b;
        if (bytes > MAX_XFER) {
            return SC_BAD_FIELD;
        }
        /* Reads deliver data to the host. Writes and compares consume it. */
        DMAAccess access = cmd->opcode == IO_READ ? DMA_WRITE : DMA_READ;
        unsigned status = cmd->flags ? map_sgl(s, cmd, &b, bytes, access)
                                     : map_prps(s, cmd, &b, bytes, access);
        if (status) {
            return status;
        }
        if (cmd->opcode == IO_COMPARE) {
            return compare(s, &b, offset);
        }
        bool write = cmd->opcode == IO_WRITE;
        uint32_t done = 0;
        if (!block_transfer(s->disk, b.iov, b.count, offset, write, &done)) {
            return write ? SC_WRITE_FAULT : SC_READ_ERROR;
        }
        if (!write) {
            s->sectors_read += blocks;
            s->host_reads++;
            return SC_SUCCESS;
        }
    }
    if ((!s->write_cache || (cmd->cdw12 & IO_FUA)) && !block_flush(s->disk)) {
        return SC_WRITE_FAULT;
    }
    s->sectors_written += blocks;
    s->host_writes++;
    return SC_SUCCESS;
}

/* Identify payloads are byte-addressed so the wire format is independent
 * of the host compiler's packing and endianness. */
static void identify_controller(NvmeCtrl* s, uint8_t* id) {
    stw_le_p(id, s->vid);
    stw_le_p(id + 2, s->ssvid);
    memset(id + 4, ' ', 68);
    memcpy(id + 4, s->serial, strlen(s->serial));
    memcpy(id + 24, "AEMU NVMe", 9);
    memcpy(id + 64, "1.0", 3);
    id[77] = MDTS;
    stw_le_p(id + 78, 1); /* Controller identifier */
    stl_le_p(id + 80, NVME_VERSION);
    id[111] = 1;                      /* I/O controller */
    id[260] = 3;                      /* One read-only firmware slot */
    id[261] = 7;                      /* Per-NS SMART, effects, offsets */
    stw_le_p(id + 266, WARNING_TEMP); /* Temperatures in kelvins */
    stw_le_p(id + 268, CRITICAL_TEMP);
    stq_le_p(id + 280, s->blocks * BLOCK_BYTES);
    id[512] = 0x66; /* Only 64-byte SQEs */
    id[513] = 0x44; /* Only 16-byte CQEs */
    stw_le_p(id + 514, MAX_DEPTH);
    stl_le_p(id + 516, 1);                   /* Single namespace */
    stw_le_p(id + 520, (1 << 0) | (1 << 3)); /* Compare and write zeroes */
    id[525] = !s->readonly;                  /* Volatile write cache */
    id[536] = 1;                             /* Byte-aligned data block SGLs */
    snprintf((char*)id + 768, 256, "nqn.2026-12.org.aemu:%s", s->serial);
    stw_le_p(id + 2048, 100); /* Power state 0, 1 W */
}

static unsigned identify(NvmeCtrl* s, const NvmeCmd* cmd) {
    uint8_t id[PAGE_BYTES] = {0};
    switch (cmd->cdw10 & 0xff) {
    case 0x00: /* Identify namespace */
    case 0x11:
        if (cmd->nsid != 1) {
            return SC_BAD_NS;
        }
        stq_le_p(id, s->blocks);
        stq_le_p(id + 8, s->blocks);
        stq_le_p(id + 16, s->blocks);
        stq_le_p(id + 48, s->blocks * BLOCK_BYTES);
        id[99] = s->readonly;
        memcpy(id + 120, s->eui, sizeof(s->eui));
        id[130] = 9; /* LBA format 0, 2^9 bytes, no metadata */
        break;
    case 0x01:
        identify_controller(s, id);
        break;
    case 0x02: /* Active or allocated namespace IDs strictly above NSID */
    case 0x10:
        if (cmd->nsid >= UINT32_MAX - 1) {
            return SC_BAD_NS;
        }
        if (!cmd->nsid) {
            stl_le_p(id, 1);
        }
        break;
    case 0x03: /* Namespace identification descriptor list */
        if (cmd->nsid != 1) {
            return SC_BAD_NS;
        }
        id[0] = 1;
        id[1] = sizeof(s->eui);
        memcpy(id + 4, s->eui, sizeof(s->eui));
        break;
    default:
        return SC_BAD_FIELD;
    }
    return copy_to_guest(s, cmd, id, sizeof(id));
}

static bool temperature_warning(const NvmeCtrl* s) {
    return COMPOSITE_TEMP >= s->temp_high || COMPOSITE_TEMP <= s->temp_low;
}

/* Coalesce notifications of a given type until Get Log Page clears the
 * mask. A SMART warning and a doorbell error may be pending independently. */
static void queue_event(NvmeCtrl* s, unsigned type, unsigned info, unsigned log) {
    if (!(s->event_mask & (1u << type)) && !s->event[type]) {
        s->event[type] = (log << 16) | (info << 8) | type;
    }
}

static unsigned get_log(NvmeCtrl* s, const NvmeCmd* cmd) {
    uint8_t log[PAGE_BYTES] = {0};
    uint64_t offset = cmd->cdw12 | ((uint64_t)cmd->cdw13 << 32);
    uint32_t numd = (cmd->cdw10 >> 16) | (cmd->cdw11 << 16);
    uint32_t size = sizeof(log);
    unsigned id = cmd->cdw10 & 0xff;

    if (numd >= MAX_XFER / 4 || (offset & 3)) {
        return SC_BAD_FIELD;
    }
    switch (id) {
    case 1:
        size = sizeof(s->last_error);
        memcpy(log, s->last_error, sizeof(s->last_error));
        break;
    case 2: /* SMART / Health. Data units count thousands of 512-byte units. */
        if (cmd->nsid != 1 && cmd->nsid != UINT32_MAX) {
            return SC_BAD_NS;
        }
        size = 512;
        log[0] = temperature_warning(s) ? SMART_TEMP_WARNING : 0;
        stw_le_p(log + 1, COMPOSITE_TEMP);
        log[3] = 100;
        log[4] = 10;
        stq_le_p(log + 32, DIV_ROUND_UP(s->sectors_read, 1000));
        stq_le_p(log + 48, DIV_ROUND_UP(s->sectors_written, 1000));
        stq_le_p(log + 64, s->host_reads);
        stq_le_p(log + 80, s->host_writes);
        stq_le_p(log + 112, 1); /* power cycles */
        stq_le_p(log + 176, s->errors);
        break;
    case 3:
        size = 512;
        log[0] = 1;
        memcpy(log + 8, "1.0     ", 8);
        break;
    case 4: /* No changes to the namespace list. */
        break;
    case 5: { /* Commands supported and effects */
        static const uint8_t admin[] = {
            ADMIN_DELETE_SQ,
            ADMIN_CREATE_SQ,
            ADMIN_GET_LOG,
            ADMIN_DELETE_CQ,
            ADMIN_CREATE_CQ,
            ADMIN_IDENTIFY,
            ADMIN_ABORT,
            ADMIN_SET_FEATURES,
            ADMIN_GET_FEATURES,
            ADMIN_ASYNC_EVENT,
        };
        for (unsigned i = 0; i < ARRAY_SIZE(admin); ++i) {
            log[4 * admin[i]] = 1;
        }
        log[1024 + 4 * IO_FLUSH] = 1;
        log[1024 + 4 * IO_READ] = 1;
        log[1024 + 4 * IO_COMPARE] = 1;
        log[1024 + 4 * IO_WRITE] = 3; /* Changes logical block contents */
        log[1024 + 4 * IO_WRITE_ZEROES] = 3;
        break;
    }
    default:
        return SC_BAD_LOG;
    }
    if (offset >= size) {
        return SC_BAD_FIELD;
    }
    unsigned bytes = MIN(4 * (numd + 1), size - offset);
    unsigned status = copy_to_guest(s, cmd, log + offset, bytes);
    bool retain = cmd->cdw10 & (1u << 15);
    if (!status && !retain && (id == 1 || id == 2)) {
        unsigned type = id == 1 ? EVENT_ERROR : EVENT_SMART;
        s->event_mask &= ~(1u << type);
        s->event[type] = 0;
    }
    return status;
}

static unsigned features(NvmeCtrl* s, const NvmeCmd* cmd, uint32_t* result) {
    bool set = cmd->opcode == ADMIN_SET_FEATURES;
    unsigned sel = set ? 0 : (cmd->cdw10 >> 8) & 7;
    uint32_t value = cmd->cdw11;
    uint32_t current = 0, initial = 0;
    bool changeable = false;

    if (set && (cmd->cdw10 & (1u << 31))) {
        return SC_NOT_SAVABLE;
    }
    switch (cmd->cdw10 & 0xff) {
    case 1:  /* Round-robin arbitration */
    case 2:  /* Power state 0 */
    case 5:  /* Error recovery */
    case 8:  /* No interrupt coalescing */
    case 10: /* Write atomicity */
        if (set && value) {
            return SC_BAD_FIELD;
        }
        break;
    case 4: { /* Temperature threshold for the composite sensor */
        unsigned sensor = (value >> 16) & 15;
        unsigned threshold = (value >> 20) & 3;
        if (threshold > 1) {
            return SC_BAD_FIELD;
        }
        changeable = true;
        if (sensor && !(set && sensor == 15)) {
            break; /* No secondary sensors */
        }
        uint16_t* limit = threshold ? &s->temp_low : &s->temp_high;
        if (set) {
            bool was_active = temperature_warning(s);
            *limit = value & 0xffff;
            if (!was_active && temperature_warning(s) &&
                (s->async_config & SMART_TEMP_WARNING)) {
                queue_event(s, EVENT_SMART, 1, 2);
            }
        }
        current = *limit;
        initial = threshold ? 0 : WARNING_TEMP;
        break;
    }
    case 6: /* Volatile write cache */
        changeable = !s->readonly;
        initial = !s->readonly;
        if (set) {
            if (value > initial) {
                return SC_BAD_FIELD;
            }
            if (s->write_cache && !value && !block_flush(s->disk)) {
                return SC_WRITE_FAULT;
            }
            s->write_cache = value;
        }
        current = s->write_cache;
        break;
    case 7: /* Number of queues, zero-based */
        changeable = true;
        initial = (MAX_QID - 1) | ((MAX_QID - 1) << 16);
        if (set) {
            unsigned nsq = value & 0xffff, ncq = value >> 16;
            if (nsq == 0xffff || ncq == 0xffff) {
                return SC_BAD_FIELD;
            }
            for (unsigned q = 1; q <= MAX_QID; ++q) {
                if (s->sq[q].ring.size || s->cq[q].ring.size) {
                    return SC_CMD_SEQ;
                }
            }
            s->sq_count = MIN(nsq + 1, MAX_QID);
            s->cq_count = MIN(ncq + 1, MAX_QID);
        }
        current = (s->sq_count - 1) | ((s->cq_count - 1) << 16);
        break;
    case 9: { /* Interrupt vector configuration */
        unsigned vector = value & 0xffff;
        if (vector > MAX_QID) {
            return SC_BAD_FIELD;
        }
        unsigned bit = 1u << vector;
        bool admin = vector == s->cq[0].vector;
        /* The admin queue never participates in interrupt coalescing. */
        if (set) {
            if (admin || (value & (1u << 16))) {
                s->no_coalescing |= bit;
            } else {
                s->no_coalescing &= ~bit;
            }
        }
        changeable = !admin;
        initial = vector | (admin ? 1u << 16 : 0);
        current = vector | ((s->no_coalescing & bit) ? 1u << 16 : 0);
        break;
    }
    case 11: /* Asynchronous Event Configuration */
        changeable = true;
        if (set) {
            s->async_config = value;
        }
        current = s->async_config;
        break;
    default:
        return SC_BAD_FIELD;
    }
    if (!set) {
        switch (sel) {
        case 0:
            *result = current;
            break;
        case 1:
        case 2:
            *result = initial;
            break; /* No saved features */
        case 3:
            *result = changeable ? 4 : 0;
            break;
        default:
            return SC_BAD_FIELD;
        }
    } else if ((cmd->cdw10 & 0xff) == 7) {
        *result = current;
    }
    return SC_SUCCESS;
}

/* Cache the queue's DMA address only. Each access checks the current
 * mapping, device state and permissions again. */
static bool queue_memory(NvmeCtrl* s, uint64_t base, unsigned entries, bool sq) {
    unsigned bytes = entries * (sq ? SQE_BYTES : CQE_BYTES);
    return !(base & (PAGE_BYTES - 1)) &&
           dma_map(s->dma, base, bytes, sq ? DMA_READ : DMA_WRITE);
}

static unsigned create_queue(NvmeCtrl* s, const NvmeCmd* cmd) {
    bool sq = cmd->opcode == ADMIN_CREATE_SQ;
    unsigned qid = cmd->cdw10 & 0xffff;
    unsigned count = (cmd->cdw10 >> 16) + 1;
    unsigned target = cmd->cdw11 >> 16;

    if (!qid || qid > (sq ? s->sq_count : s->cq_count) ||
        (sq ? s->sq[qid].ring.size : s->cq[qid].ring.size)) {
        return SC_BAD_QID;
    }
    if (count < 2 || count > MAX_DEPTH) {
        return SC_BAD_SIZE;
    }
    if (!(cmd->cdw11 & 1) || !queue_memory(s, cmd->prp1, count, sq)) {
        return SC_BAD_FIELD;
    }
    NvmeRing ring = {.base = cmd->prp1, .size = count};
    if (sq) {
        if (!target || target > MAX_QID || !s->cq[target].ring.size) {
            return SC_BAD_CQ;
        }
        s->sq[qid] = (NvmeSQ){.ring = ring, .cqid = target};
    } else {
        if (target > (s->irq_mode == NVME_IRQ_VECTORED ? MAX_QID : 0)) {
            return SC_BAD_VECTOR;
        }
        s->cq[qid] = (NvmeCQ){.ring = ring, .vector = target, .irq = (cmd->cdw11 & 2) != 0, .phase = true};
    }
    return SC_SUCCESS;
}

static void update_line(NvmeCtrl* s);

static unsigned delete_queue(NvmeCtrl* s, const NvmeCmd* cmd) {
    unsigned qid = cmd->cdw10 & 0xffff;
    if (!qid || qid > MAX_QID) {
        return SC_BAD_QID;
    }
    if (cmd->opcode == ADMIN_DELETE_SQ) {
        if (!s->sq[qid].ring.size) {
            return SC_BAD_QID;
        }
        s->sq[qid] = (NvmeSQ){0};
    } else {
        if (!s->cq[qid].ring.size) {
            return SC_BAD_QID;
        }
        for (unsigned i = 1; i <= MAX_QID; ++i) {
            if (s->sq[i].ring.size && s->sq[i].cqid == qid) {
                return SC_BAD_DELETE;
            }
        }
        s->cq[qid] = (NvmeCQ){0};
        update_line(s);
    }
    return SC_SUCCESS;
}

static unsigned admin_command(NvmeCtrl* s, const NvmeCmd* cmd, uint32_t* result) {
    if (s->aer == (unsigned)cmd->cid + 1) {
        return SC_CID_CONFLICT;
    }
    switch (cmd->opcode) {
    case ADMIN_CREATE_CQ:
    case ADMIN_CREATE_SQ:
        return create_queue(s, cmd);
    case ADMIN_DELETE_CQ:
    case ADMIN_DELETE_SQ:
        return delete_queue(s, cmd);
    case ADMIN_IDENTIFY:
        return identify(s, cmd);
    case ADMIN_GET_LOG:
        return get_log(s, cmd);
    case ADMIN_SET_FEATURES:
    case ADMIN_GET_FEATURES:
        return features(s, cmd, result);
    case ADMIN_ABORT:
        /* Ordinary operations complete in one dispatch. Only an AER can
         * still be outstanding after the submission head has advanced. */
        if (!(cmd->cdw10 & 0xffff) && s->aer == (cmd->cdw10 >> 16) + 1) {
            s->abort_aer = true;
        } else {
            *result = 1;
        }
        return SC_SUCCESS;
    case ADMIN_ASYNC_EVENT:
        if (s->aer) {
            return SC_AER_LIMIT;
        }
        s->aer = (unsigned)cmd->cid + 1;
        return DEFER_COMPLETION;
    default:
        return SC_BAD_OPCODE;
    }
}

/* INTx is level-triggered until the host has consumed every unmasked
 * completion. Message interrupts are generated at completion time. */
static bool irq_pending(const NvmeCtrl* s) {
    for (unsigned q = 0; q <= MAX_QID; ++q) {
        const NvmeCQ* cq = &s->cq[q];
        if (cq->irq && cq->ring.tail != cq->ring.head && !(s->intms & (1u << cq->vector))) {
            return true;
        }
    }
    return false;
}

static void update_line(NvmeCtrl* s) {
    qemu_set_irq(&s->irq[0], s->irq_mode == NVME_IRQ_LINE && irq_pending(s));
}

void nvme_set_irq_mode(NvmeCtrl* s, NvmeIrqMode mode) {
    s->irq_mode = mode;
    update_line(s);
}

static unsigned next_index(const NvmeRing* q, unsigned index) {
    return index + 1 == q->size ? 0 : index + 1;
}

static bool can_complete(const NvmeCQ* cq) {
    return next_index(&cq->ring, cq->ring.tail) != cq->ring.head;
}

static void complete(NvmeCtrl* s, unsigned sqid, unsigned cid, unsigned status, uint32_t result) {
    NvmeSQ* sq = &s->sq[sqid];
    NvmeCQ* cq = &s->cq[sq->cqid];
    NvmeRing* q = &cq->ring;
    uint8_t* entry = dma_map(s->dma, q->base + q->tail * CQE_BYTES, CQE_BYTES, DMA_WRITE);
    if (!entry) {
        s->csts |= CSTS_CFS;
        return;
    }

    stl_le_p(entry, result);
    stl_le_p(entry + 4, 0);
    stw_le_p(entry + 8, sq->ring.head);
    stw_le_p(entry + 10, sqid);
    stw_le_p(entry + 12, cid);
    stw_le_p(entry + 14, (status << 1) | cq->phase);
    q->tail = next_index(q, q->tail);
    if (!q->tail) {
        cq->phase = !cq->phase;
    }
    if (cq->irq && (s->irq_mode == NVME_IRQ_VECTORED || !(s->intms & (1u << cq->vector)))) {
        qemu_irq_raise(&s->irq[cq->vector]);
    }
}

static void record_error(NvmeCtrl* s, unsigned qid, const NvmeCmd* cmd, unsigned status) {
    uint8_t* log = s->last_error;
    stq_le_p(log, ++s->errors);
    stw_le_p(log + 8, qid);
    stw_le_p(log + 10, cmd->cid);
    stw_le_p(log + 12, status << 1);
    stw_le_p(log + 14, UINT16_MAX);
    stl_le_p(log + 16, qid ? cmd->cdw10 : 0);
    stl_le_p(log + 20, qid ? cmd->cdw11 : 0);
    stl_le_p(log + 24, cmd->nsid);
}

static void submit(NvmeCtrl* s, unsigned qid) {
    NvmeRing* q = &s->sq[qid].ring;
    const uint8_t* entry = dma_map(s->dma, q->base + q->head * SQE_BYTES, SQE_BYTES, DMA_READ);
    if (!entry) {
        s->csts |= CSTS_CFS;
        return;
    }
    /* Snapshot before DMA, even when the destination overlaps this SQE. */
    NvmeCmd cmd = {
        .opcode = entry[0],
        .flags = entry[1],
        .cid = lduw_le_p(entry + 2),
        .nsid = ldl_le_p(entry + 4),
        .prp1 = ldq_le_p(entry + 24),
        .prp2 = ldq_le_p(entry + 32),
        .cdw10 = ldl_le_p(entry + 40),
        .cdw11 = ldl_le_p(entry + 44),
        .cdw12 = ldl_le_p(entry + 48),
        .cdw13 = ldl_le_p(entry + 52),
    };
    q->head = next_index(q, q->head);

    uint32_t result = 0;
    unsigned status;
    if (cmd.flags && (!qid || (cmd.flags != 0x40 && cmd.flags != 0x80))) {
        status = SC_BAD_FIELD;
    } else if (qid) {
        status = io_command(s, &cmd);
    } else {
        status = admin_command(s, &cmd, &result);
    }
    if (status == DEFER_COMPLETION) {
        return;
    }
    if (status != SC_SUCCESS) {
        status |= SC_DNR;
        record_error(s, qid, &cmd, status);
    }
    complete(s, qid, cmd.cid, status, result);
}

/* Full CQs exert back pressure on all SQs that share them. A CQ head
 * doorbell wakes the scheduler again without polling a blocked queue. */
static bool run_one(NvmeCtrl* s) {
    if (s->aer && can_complete(&s->cq[0])) {
        if (s->abort_aer) {
            complete(s, 0, s->aer - 1, SC_ABORTED, 0);
            s->aer = 0;
            s->abort_aer = false;
            return true;
        }
        for (unsigned type = 0; type < EVENT_TYPES; type++) {
            if (s->event[type]) {
                complete(s, 0, s->aer - 1, SC_SUCCESS, s->event[type]);
                s->event_mask |= 1u << type;
                s->aer = s->event[type] = 0;
                return true;
            }
        }
    }
    for (unsigned n = 0; n <= MAX_QID; ++n) {
        unsigned qid = s->next_sq;
        s->next_sq = qid == MAX_QID ? 0 : qid + 1;
        const NvmeSQ* sq = &s->sq[qid];
        if (sq->ring.head != sq->ring.tail && can_complete(&s->cq[sq->cqid])) {
            submit(s, qid);
            return true;
        }
    }
    return false;
}

void nvme_run(void* opaque) {
    NvmeCtrl* s = opaque;
    for (unsigned i = 0; i < 4; ++i) {
        if (s->csts != CSTS_RDY || !run_one(s)) {
            return;
        }
    }
    if (s->csts == CSTS_RDY) {
        work_schedule(s->work);
    }
}

static void schedule(NvmeCtrl* s) {
    if (s->csts == CSTS_RDY) {
        work_schedule(s->work);
    }
}

static void doorbell(NvmeCtrl* s, unsigned reg, unsigned value) {
    if (s->csts != CSTS_RDY) {
        return;
    }
    unsigned id = (reg - REG_DB) / 8;
    bool completion = reg & 4;
    NvmeRing* q = NULL;
    if (id <= MAX_QID) {
        q = completion ? &s->cq[id].ring : &s->sq[id].ring;
    }
    bool invalid = !q || !q->size;
    if (invalid || value >= q->size) {
        /* Error AER with associated error information log page. */
        queue_event(s, EVENT_ERROR, invalid ? 0 : 1, 1);
    } else if (completion) {
        q->head = value;
        update_line(s);
    } else if (!s->dma->enabled) {
        /* A new submission cannot fetch its first SQE without bus mastering. */
        s->csts |= CSTS_CFS;
    } else {
        q->tail = value;
    }
    schedule(s);
}

static void disable(NvmeCtrl* s) {
    s->cc = s->csts = s->intms = s->next_sq = 0;
    s->aer = s->event_mask = s->async_config = 0;
    s->abort_aer = false;
    memset(s->event, 0, sizeof(s->event));
    s->write_cache = !s->readonly;
    s->temp_high = WARNING_TEMP;
    s->temp_low = 0;
    s->no_coalescing = 1; /* Admin CQ uses vector 0 */
    s->sq_count = s->cq_count = MAX_QID;
    memset(s->sq, 0, sizeof(s->sq));
    memset(s->cq, 0, sizeof(s->cq));
    qemu_irq_lower(&s->irq[0]);
    work_cancel(s->work);
}

void nvme_reset(NvmeCtrl* s) {
    disable(s);
    s->aqa = s->asq = s->acq = 0;
}

static void configure(NvmeCtrl* s, uint32_t cc) {
    uint32_t previous = s->cc;
    if (!(cc & CC_EN)) {
        if (s->cc & CC_EN) {
            /* A controller reset preserves the three admin queue registers. */
            disable(s);
        } else {
            s->cc = cc;
        }
        return;
    }
    if (!(s->cc & CC_EN)) {
        unsigned nsq = (s->aqa & 0xfff) + 1;
        unsigned ncq = ((s->aqa >> 16) & 0xfff) + 1;
        /* NVM command set, 4 KiB pages, round-robin arbitration. */
        s->cc = cc;
        if ((cc & 0x3ff0) || ((cc >> 16) & 0xff) != 0x46 || nsq < 2 || ncq < 2 ||
            !queue_memory(s, s->asq, nsq, true) || !queue_memory(s, s->acq, ncq, false)) {
            s->csts = CSTS_CFS;
            return;
        }
        s->sq[0].ring = (NvmeRing){.base = s->asq, .size = nsq};
        s->cq[0] = (NvmeCQ){
            .ring = {.base = s->acq, .size = ncq},
            .irq = true,
            .phase = true,
        };
        s->csts = CSTS_RDY;
    }
    if ((cc & CC_SHN) && !(previous & CC_SHN)) {
        if (!s->readonly && !block_flush(s->disk)) {
            s->csts |= CSTS_CFS;
        }
        s->csts |= CSTS_SHST_COMPLETE;
        work_cancel(s->work);
    } else if (!(cc & CC_SHN) && (previous & CC_SHN)) {
        s->csts &= ~CSTS_SHST;
        schedule(s);
    }
    s->cc = (s->cc & ~CC_SHN) | (cc & CC_SHN);
}

uint32_t nvme_read32(NvmeCtrl* s, unsigned reg) {
    switch (reg) {
    case REG_CAP:
        return (MAX_DEPTH - 1) | (1u << 16) | (1u << 24); /* CQR, TO */
    case REG_CAP + 4:
        return 1u << 5; /* NVM command set */
    case REG_VS:
        return NVME_VERSION;
    case REG_INTMS:
    case REG_INTMC:
        return s->intms;
    case REG_CC:
        return s->cc;
    case REG_CSTS:
        return s->csts;
    case REG_AQA:
        return s->aqa;
    case REG_ASQ:
        return s->asq;
    case REG_ASQ + 4:
        return s->asq >> 32;
    case REG_ACQ:
        return s->acq;
    case REG_ACQ + 4:
        return s->acq >> 32;
    default:
        return 0;
    }
}

void nvme_write32(NvmeCtrl* s, unsigned reg, uint32_t value) {
    if (reg >= REG_DB) {
        doorbell(s, reg, value);
        return;
    }
    switch (reg) {
    case REG_INTMS:
        if (s->irq_mode != NVME_IRQ_VECTORED) {
            s->intms |= value;
            update_line(s);
        }
        return;
    case REG_INTMC:
        if (s->irq_mode != NVME_IRQ_VECTORED) {
            bool pending = irq_pending(s);
            s->intms &= ~value;
            if (s->irq_mode == NVME_IRQ_MESSAGE && !pending && irq_pending(s)) {
                qemu_irq_raise(&s->irq[0]);
            }
            update_line(s);
        }
        return;
    case REG_CC:
        configure(s, value);
        return;
    }
    if (s->cc & CC_EN) {
        return;
    }
    switch (reg) {
    case REG_AQA:
        s->aqa = value & 0x0fff0fff;
        break;
    case REG_ASQ:
    case REG_ASQ + 4:
    case REG_ACQ:
    case REG_ACQ + 4: {
        uint64_t* base = reg < REG_ACQ ? &s->asq : &s->acq;
        io_write_half(base, reg & 4, value);
        break;
    }
    }
}
