/* Decode Blackwell QMD 4.1 and 5.0 for native and direct submission. */
#include "qemu/osdep.h"
#include "internal.h"
#include "qmd.h"

bool b200_qmd_header(QmdHeader* h, const uint8_t* q, unsigned version) {
    if (!version) {
        version = q[72] == 0x41 ? q[72] : q[58];
    }
    bool v41 = version == 0x41;
    if ((!v41 && version != 0x50) || q[v41 ? 72 : 58] != version) {
        return false;
    }
    uint32_t word = ldl_le_p(q + (v41 ? 0 : 16));
    unsigned latches = v41 ? word >> 28 : q[91] >> 2;
    *h = (QmdHeader){
        .version = version,
        .type = extract32(word, 23, 3),
        .depends = (uint16_t)word,
        .held = word & (1u << 30),
        .arrive = latches & 1,
        .wait = latches & 2,
        .arrive_id = ldl_le_p(q + (v41 ? 184 : 80)),
        .wait_id = ldl_le_p(q + (v41 ? 188 : 84)),
        .reference = lduw_le_p(q + (v41 ? 140 : 76)),
    };
    unsigned flags = lduw_le_p(q + (v41 ? 46 : 42));
    for (unsigned i = 0; i < ARRAY_SIZE(h->link); i++, flags >>= v41 ? 5 : 8) {
        if (!(flags & 1)) {
            continue;
        }
        unsigned op = (flags >> 1) & 7;
        uint32_t next = ldl_le_p(q + (v41 ? 56 : 48) + i * 4);
        h->link[i] = (QmdLink){.addr = (uint64_t)next << 8, .action = op, .enabled = true};
    }
    return true;
}

static uint8_t* map_argument(void* opaque, uint64_t addr, unsigned bytes, DMAAccess access) {
    return b200_map(opaque, addr, bytes, access);
}

/* QMD grid dimensions count whole preferred clusters. LARGE_GPC_CGA
 * gives the number of regular clusters per preferred tile along X/Y.
 * Select once for both ordinary dispatch and cluster launch control. */
static bool select_cluster(B200* s, const uint8_t* cga, unsigned type, uint64_t addr) {
    Grid* g = &s->grid;
    for (unsigned i = 0; i < 3; i++) {
        g->shape.cluster[i] = cga[i] & 63;
        if (!g->shape.cluster[i]) {
            return fault(s, AEMU_ACCEL_BAD_COMMAND, type, addr);
        }
    }
    unsigned large = cga[3];
    if (!large) {
        return true;
    }
    unsigned scale[] = {1 + (large & 15), 1 + (large >> 4)};
    GridShape preferred = g->shape;
    for (unsigned i = 0; i < 2; i++) {
        preferred.cluster[i] *= scale[i];
    }
    if (!b200_geometry(&preferred, g->shared_size)) {
        g->shape = preferred;
        g->preferred_cluster = true;
        return true;
    }
    /* Keep the same CTA grid when the larger shape cannot be resident. */
    for (unsigned i = 0; i < 2; i++) {
        if (g->shape.dim[i] > UINT32_MAX / scale[i]) {
            return fault(s, AEMU_ACCEL_BAD_COMMAND, large, addr);
        }
        g->shape.dim[i] *= scale[i];
    }
    return true;
}

/* Blackwell compute accepts two layouts. Decode either into the same
 * launch state, then snapshot constant bank 0 before issuing any work. */
bool b200_read_qmd(B200* s, uint64_t addr) {
    uint8_t q[AEMU_B200_QMD_SIZE];
    if ((addr & 255) || addr > UINT64_MAX - (sizeof(q) - 1)) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, s->context.qmd_version, addr);
    }
    if (!b200_read_pages(map_argument, s, addr, q, sizeof(q))) {
        return false;
    }
    bool channel = s->context.qmd_version != 0;
    QmdHeader header;
    if (!b200_qmd_header(&header, q, channel ? s->context.qmd_version : 0x50)) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, s->context.qmd_version, addr);
    }
    unsigned version = header.version, type = header.type;
    bool v41 = version == 0x41;
    unsigned banks = v41 ? 192 : 168;
    bool queue = channel && type == 0;
    if ((!queue && type < (channel ? 1 : 2)) || type > 5 ||
        queue != (s->context.queue_entries != 0)) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, version, addr);
    }
    unsigned release = v41 ? 40 : 36;
    unsigned grid = v41 ? 128 : 156;
    unsigned block = v41 ? 144 : 136;
    if ((v41 ? ldq_le_p(q + 176) : ldq_le_p(q + 28)) ||
        (!channel && (header.link[0].enabled || header.link[1].enabled ||
                      header.wait || header.arrive || (header.reference & 0xc000)))) {
        return fault(s, AEMU_ACCEL_UNSUPPORTED, version, addr);
    }
    const uint64_t mask = (UINT64_C(1) << 57) - 1;
    Grid* g = &s->grid;
    *g = (Grid){
        .null_grid = type == 1,
        .shape.cooperative = type >= 4,
        .shape.cluster = {1, 1, 1},
        .linked_sampler = q[v41 ? 71 : 57] & 2,
        .entry = (v41 ? ldq_le_p(q + 152) : ldq_le_p(q + 128) << 4) & mask,
        .local_low = v41 ? ldl_le_p(q + 64) & 0xffffff : lduw_le_p(q + 148) << 4,
        .local_high = v41 ? ldl_le_p(q + 68) & 0xffffff : lduw_le_p(q + 150) << 4,
        .shape.dim = {ldl_le_p(q + grid), lduw_le_p(q + grid + 4), lduw_le_p(q + grid + 8)},
        .shape.block = {lduw_le_p(q + block), lduw_le_p(q + block + 2), q[block + 4]},
        .shared_size = v41 ? (ldl_le_p(q + 72) >> 8) & 0x3ffff : (lduw_le_p(q + 144) & 0x7ff) * QMD50_SHARED_UNIT,
    };
    if (queue) {
        /* A queue launch has no grid dimensions. Its one consumer CTA
         * receives the batch length through SR_CirQueueIncrMinusOne. */
        g->shape.dim[0] = g->shape.dim[1] = g->shape.dim[2] = 1;
    }
    if (g->shape.cooperative) {
        /* GPU CGA dimensions count the independent blocks (or GPC
         * clusters) in one cooperative launch, not the outer grid. */
        unsigned off = v41 ? 276 : 264;
        for (unsigned i = 0; i < 3; i++) {
            unsigned count = lduw_le_p(q + off + i * 2);
            if (g->shape.dim[i] != 1 || !count) {
                return fault(s, AEMU_ACCEL_UNSUPPORTED, type, addr);
            }
            g->shape.dim[i] = count;
        }
    }
    if ((type == 3 || type == 5) && !select_cluster(s, q + (v41 ? 268 : 256), type, addr)) {
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(g->release); i++) {
        uint16_t flags = lduw_le_p(q + release + 2 * i);
        if (!(flags & 1)) {
            continue;
        }
        unsigned format = (flags >> 1) & 3;
        unsigned trap = (flags >> 10) & 3;
        if (format == 3 || trap > TRAP_THRESHOLD || (trap && !channel) ||
            ((flags & 16) && (flags & 0x200))) {
            return fault(s, AEMU_ACCEL_UNSUPPORTED, flags, addr);
        }
        /* Version 5 moved only semaphore zero, to byte 60. */
        unsigned sem = !v41 && !i ? 60 : 80 + 16 * i;
        g->release[i] = (Release){
            .address = ldq_le_p(q + sem) & mask,
            .payload = ldq_le_p(q + sem + 8),
            .size = format ? format * 4 : 16,
            .sign = flags & 0x100,
            .payload64 = flags & (1u << 12),
            .op = flags & 16 ? (flags >> 5) & 7 : EXCHANGE,
            .trap = trap,
        };
    }
    uint32_t valid = ldl_le_p(q + (v41 ? 52 : 232));
    /* Native graph nodes may carry only a dependency. R580 emits
     * 0x0x0 and R620 can keep the block shape and emit 0x1x1.
     * Complete the node without fetching a program at address zero. */
    if (v41 && type == 2 && (header.link[0].enabled || header.link[1].enabled) && !g->entry && !(valid & 1) &&
        !g->shape.dim[0] && g->shape.dim[1] == g->shape.dim[2] && g->shape.dim[1] <= 1 &&
        g->shape.block[0] && g->shape.block[0] <= 1024 && g->shape.block[1] == 1 && g->shape.block[2] == 1) {
        g->null_grid = true;
    }
    if (g->null_grid) {
        return true;
    }
    for (unsigned i = 0; i < MAX_CB; i++) {
        if (valid & (1u << (4 * i))) {
            uint64_t cb = ldq_le_p(q + banks + i * 8);
            g->bank[i].address = (cb & ((UINT64_C(1) << 51) - 1)) << 6;
            g->bank[i].size = (cb >> 51) << 4;
        }
    }
    uint64_t base = g->bank[0].address;
    if (g->bank[0].size > sizeof(s->constants)) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, g->bank[0].size, addr);
    }
    return b200_read_pages(map_argument, s, base, s->constants, g->bank[0].size);
}
