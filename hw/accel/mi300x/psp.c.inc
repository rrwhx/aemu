/* MP0 13.0.6. Model the driver-facing upload and GPCOM interfaces in
 * Linux amdgpu/{amdgpu_psp.h,psp_v13_0.c,psp_gfx_if.h}. Firmware is
 * opaque data. No code execution, signature checks or trusted services. */
#define PSP_MSG(n) ((0x16040u + (n)) * 4)

enum {
    PSP_READY = 0x80000000u,
    PSP_INIT_GPCOM = 0x20000,
    PSP_DESTROY_RINGS = 0x30000,
    PSP_SETUP_TMR = 5,
    PSP_LOAD_IP_FW = 6,
    PSP_DESTROY_TMR = 7,
    PSP_SPATIAL_PARTITION = 0x27,
    PSP_FW_VCN = 13,
    PSP_FW_VCN0_RAM = 49,
    CP_HYP_XCP_CTL = (0xa000 + 0x5828) * 4, /* GC segment 1 */
    PSP_UNKNOWN = 0x100,
    PSP_INVALID = 0xffff0006u,
    PSP_UNSUPPORTED = 0xffff000au,
    PSP_FRAME_DW = 16,
    PSP_CMD_SIZE = 1024,
    PSP_RESPONSE = 864,
    PSP_RESP_SIZE = 96,
};

static void psp_reset(MIPCI *s)
{
    s->psp = (MIPSP){ .boot = PSP_READY };
}

/* VMID 0 uploads may cross noncontiguous GART pages. */
static bool psp_pages(MIPCI *s, uint64_t addr, uint32_t bytes, unsigned access)
{
    if (!addr || (addr & (PAGE_BYTES - 1)) || !bytes || addr > UINT64_MAX - bytes) {
        return false;
    }
    while (bytes) {
        unsigned count = MIN(bytes, PAGE_BYTES);
        if (!mmhub_dma(s, addr, count, access)) {
            return false;
        }
        addr += count;
        bytes -= count;
    }
    return true;
}

static bool psp_boot(MIPCI *s, uint32_t cmd)
{
    MIPSP *p = &s->psp;
    uint64_t addr = (uint64_t)p->source << 20;
    const uint8_t *header = mmhub_dma(s, addr, 112, MI_READ);
    if (!header || memcmp(header + 16, "$PS1", 4)) {
        return false;
    }
    uint32_t bytes = ldl_le_p(header + 108);
    uint32_t payload = ldl_le_p(header + 20);
    if (bytes <= 0x300 || bytes > (1u << 20) || bytes - 0x300 != payload ||
        !psp_pages(s, addr, bytes, MI_READ)) {
        return false;
    }
    switch (cmd) {
    case 0x20000: /* SOS, following the system driver */
        if (!(p->components & (1u << 1))) {
            return false;
        }
        p->sos_version = ldl_le_p(header + 96);
        p->heartbeat = 1;
        p->control = PSP_READY;
        break;
    case 0x10000: /* system driver */
    case 0x80000: /* key database */
    case 0xb0000: /* SoC */
    case 0xc0000: /* debug */
    case 0xd0000: /* interface */
    case 0xe0000: /* RAS */
    case 0xf0000: /* IP key manager */
        break;
    default:
        return false;
    }
    p->components |= 1u << (cmd >> 16);
    return true;
}

static void psp_clear_tmr(MIPCI *s)
{
    MIPSP *p = &s->psp;
    p->tmr = p->tmr_bytes = p->used = 0;
    s->media.fw_addr = s->media.fw_size = 0;
}

static uint32_t psp_setup_tmr(MIPCI *s, uint64_t addr, uint32_t bytes)
{
    /* MP0 13.0.6 uses a boot-time reservation. Leave the discovery table
     * at the end of VRAM intact when the driver supplies no buffer. */
    if (!addr && !bytes) {
        addr = AEMU_MI_VRAM_BASE + AEMU_MI_VRAM_SIZE - MI300X_TMR_SIZE;
        bytes = MI300X_TMR_SIZE - MI300X_DISCOVERY_OFFSET;
    }
    if ((bytes & (PAGE_BYTES - 1)) || bytes > MI300X_TMR_SIZE ||
        !psp_pages(s, addr, bytes, MI_WRITE)) {
        return PSP_INVALID;
    }
    psp_clear_tmr(s);
    s->psp.tmr = addr;
    s->psp.tmr_bytes = bytes;
    return 0;
}

static uint32_t psp_stage_fw(MIPCI *s, uint64_t src, uint32_t bytes, uint32_t type,
                             uint8_t *response)
{
    MIPSP *p = &s->psp;
    uint64_t dest = p->tmr + p->used;
    switch (type) {
    case 4: case 5: /* MEC and jump table */
    case 8: case 20: case 21: case 22: /* RLC and restore lists */
    case 9: /* SDMA0 */
    case PSP_FW_VCN:
    case 67: /* register list */
    case 129: /* P2S table */
        break;
    case PSP_FW_VCN0_RAM:
        /* This payload is an indirect DPG register sequence. */
        return media_sram(s, src, bytes) ? 0 : PSP_INVALID;
    default:
        return PSP_UNSUPPORTED;
    }
    if (bytes > p->tmr_bytes - p->used ||
        !psp_pages(s, src, bytes, MI_READ) || !psp_pages(s, dest, bytes, MI_WRITE)) {
        return PSP_INVALID;
    }
    for (uint32_t i = 0; i < bytes; i += PAGE_BYTES) {
        unsigned n = MIN(bytes - i, PAGE_BYTES);
        uint8_t *to = mmhub_dma(s, dest + i, n, MI_WRITE);
        const uint8_t *from = mmhub_dma(s, src + i, n, MI_READ);
        if (!to || !from) {
            return PSP_INVALID;
        }
        memmove(to, from, n);
    }
    p->used += (bytes + PAGE_BYTES - 1) & ~(PAGE_BYTES - 1);
    if (type == PSP_FW_VCN) {
        s->media.fw_addr = dest;
        s->media.fw_size = bytes;
    }
    stq_le_p(response + 8, dest);
    return 0;
}

static uint32_t psp_command(MIPCI *s, const uint8_t *cmd, uint8_t *response)
{
    MIPSP *p = &s->psp;
    uint32_t size = ldl_le_p(cmd), version = ldl_le_p(cmd + 4);
    const uint8_t *args = cmd + 28;
    uint64_t addr = ldq_le_p(args);
    uint32_t bytes = ldl_le_p(args + 8);
    /* amdgpu leaves the optional size and version fields zero. */
    if ((size && size != PSP_CMD_SIZE) || version > 1) {
        return PSP_INVALID;
    }
    switch (ldl_le_p(cmd + 8)) {
    case PSP_SETUP_TMR:
        return psp_setup_tmr(s, addr, bytes);
    case PSP_LOAD_IP_FW:
        return psp_stage_fw(s, addr, bytes, ldl_le_p(args + 12), response);
    case PSP_DESTROY_TMR:
        psp_clear_tmr(s);
        return 0;
    case PSP_SPATIAL_PARTITION:
        /* Discovery exposes one XCC. Only the single-partition topology
         * with no IP, XCD or AID overrides is representable. */
        if (ldl_le_p(args) != 1 || ldl_le_p(args + 4) || ldq_le_p(args + 8)) {
            return PSP_UNSUPPORTED;
        }
        p->xcp_ctl = 1u << 3; /* NUM_XCC_IN_XCP=1, VIRTUAL_XCC_ID=0 */
        return 0;
    case 1: /* load TA */
    case 2: /* unload TA */
    case 3: /* invoke TA */
    case 4: /* ASD */
    case 15: /* attestation */
        return PSP_UNSUPPORTED;
    default:
        return PSP_UNKNOWN;
    }
}

static bool psp_frame(MIPCI *s, uint64_t addr)
{
    const uint8_t *frame = mmhub_dma(s, addr, PSP_FRAME_DW * 4, MI_READ);
    if (!frame || frame[32] || frame[33]) {
        return false;
    }
    uint64_t cmd_addr = ldq_le_p(frame);
    uint32_t cmd_size = ldl_le_p(frame + 8);
    uint64_t fence_addr = ldq_le_p(frame + 12);
    uint32_t value = ldl_le_p(frame + 20);
    if (!cmd_addr || !fence_addr || (cmd_addr & (PAGE_BYTES - 1)) || (fence_addr & 3) ||
        (cmd_size && cmd_size != PSP_CMD_SIZE)) {
        return false;
    }
    uint8_t *cmd = mmhub_dma(s, cmd_addr, PSP_CMD_SIZE, MI_READ | MI_WRITE);
    uint8_t *fence = mmhub_dma(s, fence_addr, 4, MI_WRITE);
    if (!cmd || !fence) {
        return false;
    }
    uint8_t response[PSP_RESP_SIZE] = {0};
    uint32_t status = psp_command(s, cmd, response);
    stl_le_p(response, status);
    memcpy(cmd + PSP_RESPONSE, response, sizeof(response));
    stl_le_p(fence, value);
    return true;
}

static bool psp_submit(MIPCI *s, uint32_t wptr)
{
    MIPSP *p = &s->psp;
    unsigned words = p->ring_bytes / 4;
    if (wptr >= words || wptr % PSP_FRAME_DW) {
        return false;
    }
    p->wptr = wptr;
    while (p->rptr != p->wptr) {
        if (!psp_frame(s, p->ring + p->rptr * 4)) {
            return false;
        }
        p->rptr = (p->rptr + PSP_FRAME_DW) % words;
    }
    return true;
}

static bool psp_control(MIPCI *s, uint32_t cmd)
{
    MIPSP *p = &s->psp;
    uint64_t addr = mi_pair(p->base_lo, p->base_hi);
    if (cmd == PSP_INIT_GPCOM) {
        if (!p->heartbeat || p->size != PAGE_BYTES || !psp_pages(s, addr, p->size, MI_READ)) {
            return false;
        }
        p->ring = addr;
        p->ring_bytes = p->size;
    } else if (cmd == PSP_DESTROY_RINGS) {
        p->ring = p->ring_bytes = 0;
    } else {
        return false;
    }
    p->wptr = p->rptr = 0;
    return true;
}

static bool psp_read(MIPCI *s, uint32_t reg, uint32_t *out)
{
    MIPSP *p = &s->psp;
    switch (reg) {
    case CP_HYP_XCP_CTL: *out = p->xcp_ctl; break;
    case PSP_MSG(35): *out = p->boot; break;
    case PSP_MSG(36): *out = p->source; break;
    case PSP_MSG(58): *out = p->sos_version; break;
    case PSP_MSG(64): *out = p->control; break;
    case PSP_MSG(67): *out = p->wptr; break;
    case PSP_MSG(68): *out = p->rptr; break;
    case PSP_MSG(69): *out = p->base_lo; break;
    case PSP_MSG(70): *out = p->base_hi; break;
    case PSP_MSG(71): *out = p->size; break;
    case PSP_MSG(81):
        *out = p->heartbeat;
        if (p->heartbeat) {
            p->heartbeat = p->heartbeat == UINT32_MAX ? 1 : p->heartbeat + 1;
        }
        break;
    default:
        return false;
    }
    return true;
}

static bool psp_write(MIPCI *s, uint32_t reg, uint32_t value)
{
    MIPSP *p = &s->psp;
    switch (reg) {
    case PSP_MSG(35): p->boot = PSP_READY | !psp_boot(s, value); break;
    case PSP_MSG(36): p->source = value; break;
    case PSP_MSG(64): p->control = PSP_READY | !psp_control(s, value); break;
    case PSP_MSG(67): p->control = PSP_READY | !psp_submit(s, value); break;
    case PSP_MSG(69): p->base_lo = value; break;
    case PSP_MSG(70): p->base_hi = value; break;
    case PSP_MSG(71): p->size = value; break;
    default:
        return false;
    }
    return true;
}

#undef PSP_MSG
