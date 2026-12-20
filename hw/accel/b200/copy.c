/* C9B5 transfer state and completion methods shared with the compute channel. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"

/* C9B5 physical, pitch-linear memory scrub, as submitted by Linux RM.
 * Synchronous completion orders the semaphore after the framebuffer write. */
static bool scrub(GB100* s, GspChannel* c, uint32_t launch) {
    uint64_t addr = ((uint64_t)c->copy[0] << 32) | c->copy[1];
    uint32_t bytes = c->copy[2];
    uint8_t* p = gb100_vram(s, addr, bytes);
    if ((launch & ~(0x0600101fu | CE_RELEASE_FLAGS)) != 0x802180 || !(launch & 3) || (launch & 3) == 3 ||
        c->phys_mode[1] || !bytes || !p) {
        return false;
    }
    anon_zero(p, bytes);
    qemu_log_mask(CPU_LOG_GB100, "gb100 C9B5 scrub fb=%#" PRIx64 " bytes=%u\n", addr, bytes);
    return gb100_copy_release(s, c, launch);
}

/* UVM populates page tables via physical copies before installing the
 * translations. Physical system memory still goes through PCI DMA. */
static uint8_t* copy_map(GB100* s, GspChannel* c, uint32_t flags, uint64_t addr,
                         unsigned size, DMAAccess access) {
    unsigned dst = access == DMA_WRITE;
    if (!(flags & (1u << (12 + dst)))) {
        return gb100_copy_map(s, c, addr, size, access);
    }
    switch (c->phys_mode[dst]) {
    case 0:
        return gb100_vram(s, addr, size);
    case 1:
        return pci_dma_map(&s->pci, addr, size, access);
    default:
        return NULL;
    }
}

/* A launch describes a rectangle within one Z slice. Depth-one blocks
 * use the same layout as the SM texture path. Pitch and origins are in
 * bytes. With REMAP enabled, line length counts input/output pixels. */
typedef struct CopySurface {
    uint64_t base;
    const CopyBlock* tile;
    unsigned pitch, stride;
} CopySurface;

static uint64_t surface_offset(const CopySurface* side, unsigned x, unsigned y) {
    const CopyBlock* b = side->tile;
    if (!b) {
        return (uint64_t)y * side->pitch + x;
    }
    return b200_block_offset_3d(b->width, b->height, (b->shape >> 4) & 15,
                                (b->shape >> 8) & 15, b->x + x, b->y + y, b->layer);
}

static bool surface_valid(const CopySurface* side, unsigned count, unsigned rows) {
    if (count > UINT32_MAX / side->stride) {
        return false;
    }
    unsigned bytes = count * side->stride;
    const CopyBlock* b = side->tile;
    if (b && ((b->shape & ~0xff0u) != 0x1000 || ((b->shape >> 4) & 15) > 5 ||
              ((b->shape >> 8) & 15) > 5 || b->depth > (1u << 16) || b->layer >= b->depth ||
              b->width > (1u << 24) || b->height > (1u << 17) ||
              b->x >= b->width || bytes > b->width - b->x ||
              b->y >= b->height || rows > b->height - b->y)) {
        return false;
    }
    return surface_offset(side, bytes - 1, rows - 1) <= UINT64_MAX - side->base;
}

typedef struct Remap {
    unsigned unit, components, source[4];
    uint8_t constants[2][4];
    bool reads;
} Remap;

static bool decode_remap(Remap* map, const GspChannel* c, CopySurface* src, CopySurface* dst) {
    uint32_t desc = c->remap;
    unsigned inputs = extract32(desc, 20, 2) + 1;
    map->unit = extract32(desc, 16, 2) + 1;
    map->components = extract32(desc, 24, 2) + 1;
    src->stride = inputs * map->unit;
    dst->stride = map->components * map->unit;
    for (unsigned i = 0; i < map->components; i++) {
        unsigned sel = extract32(desc, i * 4, 3);
        if (sel == 7 || (sel < 4 && sel >= inputs)) {
            return false;
        }
        map->source[i] = sel;
        map->reads |= sel < 4;
    }
    stl_le_p(map->constants[0], c->constant[0]);
    stl_le_p(map->constants[1], c->constant[1]);
    return !(desc & ~0x03337777u);
}

static void remap_pixel(const Remap* map, uint8_t* out, const uint8_t* in) {
    /* Snapshot before writing, including for in-place component swaps. */
    uint8_t pixel[16];
    for (unsigned i = 0; i < map->components; i++) {
        unsigned sel = map->source[i];
        const uint8_t* src = sel < 4 ? in + sel * map->unit : sel < 6 ? map->constants[sel - 4]
                                                                      : out + i * map->unit;
        memcpy(pixel + i * map->unit, src, map->unit);
    }
    memcpy(out, pixel, map->unit * map->components);
}

/* Limit the common path to whole pixels within both current mappings. */
static uint64_t fragment(const CopySurface* side, unsigned col, unsigned row, unsigned* count) {
    unsigned x = col * side->stride;
    uint64_t addr = side->base + surface_offset(side, x, row);
    unsigned bytes = 4096 - (addr & 4095);
    if (side->tile) {
        bytes = MIN(bytes, 16 - ((side->tile->x + x) & 15));
    }
    *count = MIN(*count, bytes / side->stride);
    return addr;
}

/* A pixel may straddle a page or a GOB. Resolve every byte before
 * changing the destination so a replay never repeats part of a swap. */
static bool split_pixel(GB100* s, GspChannel* c, const Remap* map,
                        const CopySurface* src, const CopySurface* dst) {
    uint8_t in[16], out[16], *target[16];
    for (unsigned i = 0; map->reads && i < src->stride; i++) {
        uint64_t addr = src->base + surface_offset(src, c->offset * src->stride + i, c->row);
        const uint8_t* p = copy_map(s, c, c->blit_flags, addr, 1, DMA_READ);
        if (!p) {
            return false;
        }
        in[i] = *p;
    }
    for (unsigned i = 0; i < dst->stride; i++) {
        uint64_t addr = dst->base + surface_offset(dst, c->offset * dst->stride + i, c->row);
        target[i] = copy_map(s, c, c->blit_flags, addr, 1, DMA_WRITE);
        if (!target[i]) {
            return false;
        }
        out[i] = *target[i];
    }
    remap_pixel(map, out, in);
    for (unsigned i = 0; i < dst->stride; i++) {
        *target[i] = out[i];
    }
    return true;
}

bool gb100_transfer(GB100* s, GspChannel* c, uint32_t flags) {
    CopySurface src = {((uint64_t)c->src[0] << 32) | c->src[1],
                       flags & 0x80 ? NULL : &c->block[0], c->pitch[0], 1};
    CopySurface dst = {((uint64_t)c->copy[0] << 32) | c->copy[1],
                       flags & 0x100 ? NULL : &c->block[1], c->pitch[1], 1};
    unsigned rows = flags & 512 ? c->rows : 1, count = c->copy[2];
    bool remap = flags & (1u << 10);
    Remap map = {.reads = !remap};
    if ((flags & ~(0x0600379fu | CE_RELEASE_FLAGS)) ||
        !(flags & 3) || (flags & 3) == 3 || !rows || !count ||
        (remap && !decode_remap(&map, c, &src, &dst)) ||
        !surface_valid(&dst, count, rows) || (map.reads && !surface_valid(&src, count, rows)) ||
        (uint64_t)(count * dst.stride) * rows > s->fb.size) {
        return false;
    }
    if (!c->blit_flags) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 transfer flags=%#x src=%#" PRIx64 " dst=%#" PRIx64 " length=%u rows=%u remap=%#x\n", flags, src.base, dst.base, count, rows, c->remap);
        c->blit_flags = flags;
    }
    unsigned budget = 64;
    for (; c->row < rows; c->row++) {
        while (c->offset < count) {
            if (!budget--) {
                return true;
            }
            unsigned n = count - c->offset;
            uint64_t to = fragment(&dst, c->offset, c->row, &n);
            uint64_t from = map.reads ? fragment(&src, c->offset, c->row, &n) : 0;
            if (!n) {
                if (!split_pixel(s, c, &map, &src, &dst)) {
                    return c->fault.access != 0;
                }
                ++c->offset;
                continue;
            }
            uint8_t* out = copy_map(s, c, flags, to, n * dst.stride, DMA_WRITE);
            if (!out) {
                return c->fault.access != 0;
            }
            const uint8_t* in = NULL;
            if (map.reads) {
                in = copy_map(s, c, flags, from, n * src.stride, DMA_READ);
                if (!in) {
                    return c->fault.access != 0;
                }
            }
            if (!remap) {
                memmove(out, in, n);
            } else if (c->remap == 0x30004) {
                for (unsigned i = 0; i < n; i++) {
                    stl_le_p(out + 4 * i, c->constant[0]);
                }
            } else {
                for (unsigned i = 0; i < n; i++) {
                    remap_pixel(&map, out + dst.stride * i, in ? in + src.stride * i : NULL);
                }
            }
            c->offset += n;
        }
        c->offset = 0;
    }
    c->blit_flags = c->row = 0;
    return gb100_copy_release(s, c, flags);
}

bool gb100_copy_method(GB100* s, GspChannel* c, unsigned m, uint32_t data) {
    switch (m) {
    case 0x240:
    case 0x244:
    case 0x248:
    case 0x24c:
        c->release[(m - 0x240) / 4] = data;
        return true;
    case 0x400:
    case 0x404:
        c->src[(m - 0x400) / 4] = data;
        return true;
    case 0x410:
    case 0x414:
        c->pitch[(m - 0x410) / 4] = data;
        return true;
    case 0x41c:
        c->rows = data;
        return true;
    case 0x408:
        c->copy[0] = data;
        return true;
    case 0x40c:
        c->copy[1] = data;
        return true;
    case 0x418:
        c->copy[2] = data;
        return true;
    case 0x260:
    case 0x264:
        c->phys_mode[(m - 0x260) / 4] = data;
        return true;
    case 0x700:
    case 0x704:
        c->constant[(m - 0x700) / 4] = data;
        return true;
    case 0x6fc:
        return !data;
    case 0x708:
        c->remap = data;
        return true;
    case 0x70c ... 0x720:
    case 0x728 ... 0x73c: {
        CopyBlock* b = &c->block[m < 0x728];
        switch (m < 0x728 ? m : m - 0x1c) {
        case 0x70c:
            b->shape = data;
            break;
        case 0x710:
            b->width = data;
            break;
        case 0x714:
            b->height = data;
            break;
        case 0x718:
            b->depth = data;
            break;
        case 0x71c:
            b->layer = data;
            break;
        case 0x720:
            b->x = data & 0xffff;
            b->y = data >> 16;
            break;
        }
        return true;
    }
    case 0x744:
    case 0x74c:
        c->block[m == 0x74c].x = data;
        return true;
    case 0x748:
    case 0x750:
        c->block[m == 0x750].y = data;
        return true;
    case 0x300:
        if ((data & 0x60) == 0x60) {
            return false;
        }
        if (!(data & ~(0x0600001cu | CE_RELEASE_FLAGS))) { /* Flush or release without a transfer. */
            return gb100_copy_release(s, c, data);
        }
        if (data & (1u << 23)) {
            return scrub(s, c, data);
        }
        return gb100_transfer(s, c, data);
    default:
        return false;
    }
}
