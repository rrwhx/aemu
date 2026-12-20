/* VCN 4.0.3 unified decode ring and JPEG 4.0.3 JRBCs. Firmware stays
 * opaque. The control protocol covers startup and decoder sessions.
 * Register numbers are DWORD addresses after applying the SOC15 segment
 * bases (vcn_4_0_3_offset.h). */
enum {
    MEDIA_BASE = 0x7800, VCN_AON = 0x7e00, VCN_VIDEO = 0x7ec0,
    VCN_LMA_CTL = 0x7e11, VCN_LMA_DATA = 0x7e12,
    VCN_PAUSE = 0x7e14, VCN_RB_DB = 0x7e72, JPEG_DB = 0x7e71,
    VCN_RB_ENABLE = 0x7e85, VCN_RPTR = 0x7eac, VCN_WPTR = 0x7ead,
    VCN_INT = 0x7ee1, VCN_BASE = 0x7eea, VCN_SIZE = 0x7eec,
    VCN_STATUS = 0x7f43, VCN_FW_SIZE = 0x7f81, VCN_VCPU = 0x7f96,
    VCN_FW_BASE = 0x8044, VCN_LMI_STATUS = 0x80b1,
    JPEG_RB0 = 0x8440, JPEG_INT = 0x8501,
    JR_WPTR = 0, JR_CNTL = 1, JR_STATUS = 9, JR_RPTR = 10, JR_SIZE = 19,
    JR_SCRATCH = 20, JR_VMID = 37, JR_BASE = 41,
    MEDIA_MAX_DW = 65536,
};

#define MEDIA_REG(s, reg) ((s)->media.regs[(reg) - MEDIA_BASE])

static unsigned jrbc(unsigned pipe)
{
    return pipe ? MEDIA_BASE + (pipe - 1) * 0x40 : JPEG_RB0;
}

static void media_reset(MIPCI *s)
{
    memset(&s->media, 0, sizeof(s->media));
    MEDIA_REG(s, VCN_LMI_STATUS) = 0x37f; /* LMI and memory channels idle */
    MEDIA_REG(s, VCN_VCPU) = 1 << 28; /* reset */
    for (unsigned i = 0; i < MI_JPEG_RINGS; i++) {
        MEDIA_REG(s, jrbc(i) + JR_STATUS) = 3;
    }
}

static bool media_reg(uint32_t reg)
{
    return (reg >= MEDIA_BASE && reg < 0x79c0) || (reg >= VCN_AON && reg < 0x8600);
}

static bool media_read(MIPCI *s, uint32_t reg, uint32_t *out)
{
    reg /= 4;
    if (!media_reg(reg)) {
        return false;
    }
    *out = MEDIA_REG(s, reg);
    return true;
}

/* Reset release requires a clock and a mapped firmware cache window.
 * Check the AMD firmware container and advertised payload extent. */
static void media_vcpu(MIPCI *s, uint32_t value)
{
    uint64_t addr = mi_pair(MEDIA_REG(s, VCN_FW_BASE), MEDIA_REG(s, VCN_FW_BASE + 1));
    uint32_t bytes = MEDIA_REG(s, VCN_FW_SIZE);
    bool ready = false;
    if (!(value & (1u << 28)) && (value & (1u << 9)) && addr &&
        bytes > 0x300 && addr <= UINT64_MAX - bytes) {
        const uint8_t *hdr = mmhub_dma(s, addr, 24, MI_READ);
        uint32_t size = hdr ? ldl_le_p(hdr + 20) : 0;
        ready = size && size <= bytes - 0x300 && !memcmp(hdr + 16, "$PS1", 4) &&
                mmhub_dma(s, addr + 0x300 + size - 1, 1, MI_READ);
    }
    MEDIA_REG(s, VCN_VCPU) = value;
    MEDIA_REG(s, VCN_STATUS) = ready ? 2 : 0;
    if (!ready) {
        s->media.session = 0;
    }
}

static void media_store(MIPCI *s, unsigned reg, uint32_t value)
{
    if (reg == VCN_VCPU) {
        media_vcpu(s, value);
        return;
    }
    if (reg == VCN_STATUS) {
        /* Driver writes can set BUSY. Only VCPU boot asserts READY. */
        value = (value & ~2u) | (MEDIA_REG(s, reg) & 2);
    }
    MEDIA_REG(s, reg) = value;
}

/* Linux amdgpu_vcn.h SOC15_DPG_MODE_OFFSET converts the video and
 * always-on segments to internal offsets for both direct and PSP loads. */
static bool media_dpg(MIPCI *s, unsigned offset, uint32_t value, bool indirect)
{
    unsigned reg;
    if (offset < 0x8600 - VCN_VIDEO) {
        reg = VCN_VIDEO + offset;
    } else if (offset >= 0xc000 && offset < 0xc0c0) {
        reg = VCN_AON + offset - 0xc000;
    } else {
        return false;
    }
    if (indirect) {
        /* PSP fills the firmware fields omitted from the SRAM upload. */
        if (reg == VCN_FW_BASE) {
            value = s->media.fw_addr;
        } else if (reg == VCN_FW_BASE + 1) {
            value = s->media.fw_addr >> 32;
        } else if (reg == VCN_FW_SIZE) {
            value = s->media.fw_size;
        }
    }
    media_store(s, reg, value);
    return true;
}

static bool media_sram(MIPCI *s, uint64_t addr, uint32_t bytes)
{
    if (!s->media.fw_size || bytes < 16 || bytes > PAGE_BYTES || (bytes & 7)) {
        return false;
    }
    /* The first pair selects the accelerator I/O die. We expose AID 0. */
    const uint8_t *regs = mmhub_dma(s, addr, bytes, MI_READ);
    if (!regs || (uint32_t)ldl_le_p(regs) != 0xdeadbeef || ldl_le_p(regs + 4)) {
        return false;
    }
    for (unsigned i = 8; i < bytes; i += 8) {
        if (!media_dpg(s, ldl_le_p(regs + i), ldl_le_p(regs + i + 4), true)) {
            return false;
        }
    }
    return true;
}

/* DW-addressed commands. Ring pointers wrap, IB pointers do not. The
 * direct jobs here use MMHUB VMID 0, including non-contiguous GART pages. */
typedef struct MediaStream {
    uint64_t base;
    unsigned pos, left, mask, indirect_dw;
} MediaStream;

static bool media_next(MIPCI *s, MediaStream *stream, uint32_t *word)
{
    if (!stream->left) {
        return false;
    }
    uint64_t addr = stream->base + stream->pos * 4;
    const uint8_t *p = mmhub_dma(s, addr, 4, MI_READ);
    if (!p) {
        return false;
    }
    *word = ldl_le_p(p);
    stream->pos = (stream->pos + 1) & stream->mask;
    stream->left--;
    return true;
}

static bool media_fence(MIPCI *s, uint64_t addr, uint32_t value)
{
    uint8_t *p = mmhub_dma(s, addr, 4, MI_WRITE);
    if (!p || (addr & 3)) {
        return false;
    }
    stl_le_p(p, value);
    return true;
}

/* Unified queue checksum and decode buffer descriptors from amdgpu_vcn.c.
 * 4.0.3 is decode-only. Support opening and closing a decoder session. */
static bool vcn_ib(MIPCI *s, uint64_t addr, unsigned size)
{
    /* 4 checksum words, 4 engine words, 2 packet words and the 33-word
     * amdgpu_vcn_decode_buffer. Only its message address is enabled. */
    enum { BUFFER = 33, PACKET = 2 + BUFFER, PAYLOAD = 4 + PACKET };
    uint32_t ib[4 + PAYLOAD], checksum = 0;
    if (size < ARRAY_SIZE(ib) || size > 64 || (addr & 3) || addr > UINT64_MAX - size * 4) {
        return false;
    }
    MediaStream stream = { .base = addr, .left = size, .mask = UINT32_MAX };
    for (unsigned i = 0; i < ARRAY_SIZE(ib); i++) {
        if (!media_next(s, &stream, &ib[i])) {
            return false;
        }
        if (i >= 4) {
            checksum += ib[i];
        }
    }
    if (ib[0] != 16 || ib[1] != 0x30000002 || ib[2] != checksum || ib[3] != PAYLOAD ||
        ib[4] != 16 || ib[5] != 0x30000001 || ib[6] != 3 || ib[7] != PAYLOAD * 4 ||
        ib[8] != PACKET * 4 || ib[9] != 1 || ib[10] != 1) {
        return false;
    }
    while (stream.left) {
        uint32_t pad;
        if (!media_next(s, &stream, &pad) || pad) {
            return false;
        }
    }
    uint64_t msg_addr = mi_pair(ib[12], ib[11]);
    const uint8_t *m = mmhub_dma(s, msg_addr, 24, MI_READ);
    if (!m || (msg_addr & (PAGE_BYTES - 1)) || ldl_le_p(m) != 40) {
        return false;
    }
    uint32_t bytes = ldl_le_p(m + 4), count = ldl_le_p(m + 8), op = ldl_le_p(m + 12);
    uint32_t handle = ldl_le_p(m + 16);
    if (op == 0 && handle && !s->media.session && bytes == 56 && count == 1) {
        m = mmhub_dma(s, msg_addr, bytes, MI_READ);
        if (!m || ldl_le_p(m + 24) != 1 || ldl_le_p(m + 28) != 40 ||
            ldl_le_p(m + 32) != 16 || !ldl_le_p(m + 48) || !ldl_le_p(m + 52)) {
            return false;
        }
        s->media.session = handle;
        return true;
    }
    if (op == 2 && handle && s->media.session == handle && bytes == 24 && !count) {
        s->media.session = 0;
        return true;
    }
    return false;
}

static bool vcn_packet(MIPCI *s, MediaStream *stream)
{
    uint32_t cmd, vmid, lo, hi, data;
    if (!media_next(s, stream, &cmd)) {
        return false;
    }
    switch (cmd) {
    case 0: /* NOP */
    case 1: /* END */
        return true;
    case 2: /* IB */
        return media_next(s, stream, &vmid) && !vmid &&
               media_next(s, stream, &lo) && media_next(s, stream, &hi) &&
               media_next(s, stream, &data) && vcn_ib(s, mi_pair(lo, hi), data);
    case 3: /* FENCE */
        return media_next(s, stream, &lo) && media_next(s, stream, &hi) &&
               media_next(s, stream, &data) && media_fence(s, mi_pair(lo, hi), data);
    case 4: /* TRAP */
        return !(MEDIA_REG(s, VCN_INT) & 2) || ih_post(s, 0x10, 119, 0, 0, 0);
    default:
        return false;
    }
}

/* PACKETJ uses local JRBC offsets (jpeg_v4_0_3.h). IB execution is
 * limited to a single level. Only the ring can issue a fence or a trap. */
static bool jpeg_packet(MIPCI *s, unsigned pipe, MediaStream *stream, bool indirect)
{
    static const uint8_t src[] = {153, 149, 151, 171, 172, 173, 174, 175};
    MIJpeg *j = &s->media.jpeg[pipe];
    unsigned rb = jrbc(pipe);
    uint32_t op, value;
    if (!media_next(s, stream, &op) || !media_next(s, stream, &value)) {
        return false;
    }
    switch (op) {
    case 0x60000000: return !value; /* NOP */
    case 0x4094: MEDIA_REG(s, rb + JR_SCRATCH) = value; return true;
    }
    if (indirect) {
        return false;
    }

    switch (op) {
    case 0x1bfff: j->external = value; return true;
    case 0x18000: /* MMHUB deep sleep inhibit, released at job end */
        return j->external == 0x62a04 && (value & 0x7fffffff) == 0x4000;
    case 0x40a4: j->ib_vmid = value; return !value;
    case 0x40a6: return !value; /* JPEG VMID */
    case 0x40b6: case 0x40b7:
        io_write_half(&j->ib, op == 0x40b7, value);
        return true;
    case 0x4082: j->ib_size = value; return true;
    case 0x42d4: case 0x42d5:
        return value == MEDIA_REG(s, rb + JR_BASE + (op == 0x42d5));
    case 0x20000000: { /* Execute indirect buffer */
        if (value || j->ib_vmid || (j->ib & 3) || !j->ib_size ||
            j->ib_size > MEDIA_MAX_DW - stream->indirect_dw ||
            j->ib > UINT64_MAX - j->ib_size * 4) {
            return false;
        }
        stream->indirect_dw += j->ib_size;
        MediaStream ib = { .base = j->ib, .left = j->ib_size, .mask = UINT32_MAX };
        MEDIA_REG(s, rb + JR_STATUS) &= ~2u;
        while (ib.left) {
            if (!jpeg_packet(s, pipe, &ib, true)) {
                return false;
            }
        }
        MEDIA_REG(s, rb + JR_STATUS) |= 2;
        return true;
    }
    case 0x4085: return true; /* wait timer, execution is synchronous */
    case 0x4084: j->reference = value; return true;
    case 0x33004089: return (MEDIA_REG(s, rb + JR_STATUS) & value) == (j->reference & value);
    case 0x404e: j->data = value; return true;
    case 0x404f: return value == j->data;
    case 0x40ab: case 0x40ac:
        io_write_half(&j->fence, op == 0x40ac, value);
        return true;
    case 0x404d: return value == 8 && media_fence(s, j->fence, j->data);
    case 0x4000404d: return !value; /* GPCOM command completed */
    case 0x70000000:
        return !value && (!(MEDIA_REG(s, JPEG_INT) & (0x100u << pipe)) ||
                          ih_post(s, 0x10, src[pipe], pipe, 0, 0));
    default: return false;
    }
}

static void media_submit(MIPCI *s, unsigned ring)
{
    unsigned pipe = ring ? ring - 1 : 0;
    unsigned rb = jrbc(pipe);
    unsigned lo = ring ? rb + JR_BASE : VCN_BASE;
    unsigned status = ring ? rb + JR_STATUS : VCN_STATUS;
    uint32_t *head = &MEDIA_REG(s, ring ? rb + JR_RPTR : VCN_RPTR);
    uint32_t tail = MEDIA_REG(s, ring ? rb + JR_WPTR : VCN_WPTR);
    uint32_t size = MEDIA_REG(s, ring ? rb + JR_SIZE : VCN_SIZE);
    uint64_t base = mi_pair(MEDIA_REG(s, lo), MEDIA_REG(s, lo + 1));
    if (*head == tail) {
        return;
    }
    if (ring) {
        if (MEDIA_REG(s, rb + JR_CNTL) != 2 || MEDIA_REG(s, rb + JR_VMID)) {
            return;
        }
    } else if (!(MEDIA_REG(s, VCN_RB_ENABLE) & 1) || !(MEDIA_REG(s, VCN_STATUS) & 2)) {
        return;
    }
    if (!size || size > MEDIA_MAX_DW || (size & (size - 1)) || *head >= size ||
        tail >= size || (base & 3) || base > UINT64_MAX - size * 4) {
        goto error;
    }
    MediaStream stream = {
        .base = base, .pos = *head, .left = (tail - *head) & (size - 1), .mask = size - 1,
    };
    while (stream.left) {
        if (!(ring ? jpeg_packet(s, pipe, &stream, false) : vcn_packet(s, &stream))) {
            goto error;
        }
        *head = stream.pos;
    }
    MEDIA_REG(s, status) = ring ? 3 : 2;
    return;

error:
    /* Stall at the first unsupported packet. Do not execute its fence. */
    MEDIA_REG(s, status) = ring ? 0x100 : 5;
}

static bool media_write(MIPCI *s, uint32_t reg, uint32_t value)
{
    reg /= 4;
    if (!media_reg(reg)) {
        return false;
    }
    media_store(s, reg, value);
    switch (reg) {
    case VCN_LMA_CTL:
        if (value & 1) {
            media_dpg(s, value >> 16, MEDIA_REG(s, VCN_LMA_DATA), false);
        }
        break;
    case VCN_PAUSE:
        /* JPEG and video ACK bits directly follow their pause requests. */
        MEDIA_REG(s, reg) = (value & 5) | ((value & 5) << 1);
        break;
    case VCN_WPTR: media_submit(s, 0); break;
    default:
        for (unsigned i = 0; i < MI_JPEG_RINGS; i++) {
            if (reg == jrbc(i) + JR_WPTR) {
                media_submit(s, i + 1);
                break;
            }
        }
        break;
    }
    return true;
}

static bool media_doorbell(MIPCI *s, uint32_t off, uint32_t value)
{
    for (unsigned ring = 0; ring <= MI_JPEG_RINGS; ring++) {
        unsigned db = ring ? (ring == 1 ? JPEG_DB : JPEG_DB + ring - 1 - 0x15) : VCN_RB_DB;
        uint32_t ctrl = MEDIA_REG(s, db);
        if ((ctrl & 0x40000000) && (ctrl & 0xffffffc) == off) {
            unsigned wptr = ring ? jrbc(ring - 1) + JR_WPTR : VCN_WPTR;
            return media_write(s, wptr * 4, value);
        }
    }
    return false;
}

#undef MEDIA_REG
