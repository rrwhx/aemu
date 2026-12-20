/* A single SM100 dispatch. Serialize only the inputs consumed by the SM,
 * independent of the host ABI and the transport's launch descriptor. */
#include "qemu/osdep.h"
#include "capture.h"

static const uint8_t magic[8] = {'A', 'E', 'M', 'U', 'S', 'M', 1, 0};

B200Outcome b200_outcome(const B200* s) {
    const AccelCommand* cmd = &s->parent.cmd;
    return (B200Outcome){
        .steps = cmd->steps,
        .pc = s->pc,
        .lo = s->lo,
        .hi = s->hi,
        .warp = s->warp_id,
        .fault = cmd->fault,
        .status = cmd->status,
        .error = cmd->error,
        .detail = cmd->detail,
    };
}

typedef struct Header {
    uint32_t count, limit;
    Grid grid;
    B200Context context;
    B200Outcome result;
} Header;

/* Fields have fixed little-endian widths. CTA residency and other
 * derived values are recomputed by the launch path. */
static bool header_io(FILE* fp, Header* h, bool save) {
    uint8_t bytes[8];
    if (save) {
        if (fwrite(magic, 1, sizeof(magic), fp) != sizeof(magic)) {
            return false;
        }
    } else if (fread(bytes, 1, sizeof(bytes), fp) != sizeof(bytes) ||
               memcmp(bytes, magic, sizeof(magic))) {
        return false;
    }

#define SM_FIELD(name, size)                          \
    do {                                              \
        if (save) {                                   \
            stn_le_p(bytes, size, h->name);           \
            if (fwrite(bytes, 1, size, fp) != size) { \
                return false;                         \
            }                                         \
        } else {                                      \
            if (fread(bytes, 1, size, fp) != size) {  \
                return false;                         \
            }                                         \
            uint64_t raw = ldn_le_p(bytes, size);     \
            h->name = raw;                            \
            if (h->name != raw) {                     \
                return false;                         \
            }                                         \
        }                                             \
    } while (0)
    SM_FIELD(count, 4);
    SM_FIELD(limit, 4);
    SM_FIELD(grid.entry, 8);
    SM_FIELD(grid.code_size, 4);
    SM_FIELD(grid.shared_size, 4);
    SM_FIELD(grid.local_low, 4);
    SM_FIELD(grid.local_high, 4);
    for (unsigned i = 0; i < 3; i++) {
        SM_FIELD(grid.shape.dim[i], 4);
        SM_FIELD(grid.shape.cluster[i], 4);
        SM_FIELD(grid.shape.block[i], 4);
    }
    SM_FIELD(grid.shape.cooperative, 1);
    SM_FIELD(grid.shape.explicit_cluster, 1);
    SM_FIELD(grid.preferred_cluster, 1);
    SM_FIELD(grid.linked_sampler, 1);
    for (unsigned i = 0; i < MAX_CB; i++) {
        SM_FIELD(grid.bank[i].address, 8);
        SM_FIELD(grid.bank[i].size, 4);
    }
    SM_FIELD(context.shared_window, 8);
    SM_FIELD(context.local_window, 8);
    SM_FIELD(context.image_pool, 8);
    SM_FIELD(context.sampler_pool, 8);
    SM_FIELD(context.image_limit, 4);
    SM_FIELD(context.sampler_limit, 4);
    SM_FIELD(result.steps, 8);
    SM_FIELD(result.pc, 8);
    SM_FIELD(result.lo, 8);
    SM_FIELD(result.hi, 8);
    SM_FIELD(result.fault, 8);
    SM_FIELD(result.status, 4);
    SM_FIELD(result.error, 4);
    SM_FIELD(result.detail, 4);
    SM_FIELD(result.warp, 4);
#undef SM_FIELD
    return true;
}

bool b200_capture_write_header(FILE* fp, const B200* s, uint32_t count) {
    Header h = {
        .count = count,
        .limit = s->limit,
        .grid = s->grid,
        .context = s->context,
        .result = b200_outcome(s),
    };
    unsigned n = h.grid.bank[0].size;
    return n && n <= sizeof(s->constants) && header_io(fp, &h, true) &&
           fwrite(s->constants, 1, n, fp) == n;
}

bool b200_read_snapshot(FILE* fp, B200* s, B200Outcome* expected, uint32_t* count) {
    Header h = {0};
    if (!header_io(fp, &h, false)) {
        return false;
    }
    unsigned n = h.grid.bank[0].size;
    if (!h.count || h.count > B200_CAPTURE_MAX_REGIONS || !n || n > sizeof(s->constants) ||
        !h.limit || h.result.steps > h.limit || (h.grid.entry & 15) ||
        h.grid.local_low > 0xffffff || h.grid.local_high > 0xffffff ||
        !((h.result.status == AEMU_ACCEL_DONE && h.result.error == AEMU_ACCEL_OK) ||
          (h.result.status == AEMU_ACCEL_FAULT && b200_replayable_error(h.result.error))) ||
        b200_geometry(&h.grid.shape, h.grid.shared_size) || fread(s->constants, 1, n, fp) != n) {
        return false;
    }
    s->grid = h.grid;
    s->context = h.context;
    s->limit = h.limit;
    *expected = h.result;
    *count = h.count;
    return true;
}

/* A record describes a contiguous mapped span within a single page.
 * Store the initial bytes even for write-only spans, since the kernel
 * may only change a few of them. */
bool b200_capture_write_page(FILE* fp, uint64_t addr, uint32_t size, DMAAccess access,
                             const uint8_t* before, const uint8_t* after) {
    uint8_t buf[16];
    stq_le_p(buf, addr);
    stl_le_p(buf + 8, size);
    stl_le_p(buf + 12, access);
    return fwrite(buf, 1, sizeof(buf), fp) == sizeof(buf) &&
           fwrite(before, 1, size, fp) == size &&
           (!(access & DMA_WRITE) || (after && fwrite(after, 1, size, fp) == size));
}

bool b200_read_region(FILE* fp, uint64_t* addr, uint32_t* size, DMAAccess* access) {
    uint8_t buf[16];
    if (fread(buf, 1, sizeof(buf), fp) != sizeof(buf)) {
        return false;
    }
    *addr = ldq_le_p(buf);
    *size = ldl_le_p(buf + 8);
    *access = ldl_le_p(buf + 12);
    return *size && *size <= 4096 - (*addr & 4095) &&
           *access >= DMA_READ && *access <= DMA_RW;
}
