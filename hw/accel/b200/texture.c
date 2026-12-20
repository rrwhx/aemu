/* Compute texture and surface objects. A channel supplies two pools
 * of 32-byte TEXHEAD_V2 and TEXSAMP entries in GPU virtual memory. */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "internal.h"

enum { PITCH = 2,
       BLOCK = 3,
       BUFFER = 5 };
enum { UNORM,
       SNORM,
       FP,
       UINT_DATA = 6,
       SINT_DATA };
enum { WRAP,
       MIRROR,
       CLAMP,
       BORDER };

typedef struct Texture {
    uint64_t base;
    unsigned width, height, pitch, block_height;
    unsigned layout, type, bytes, channels, sources;
    bool normalized;
} Texture;

typedef struct Sampler {
    unsigned mode[2];
    bool linear;
    uint32_t border[4];
} Sampler;

static const uint8_t* descriptor(B200* s, uint64_t base, unsigned limit, unsigned index) {
    uint64_t addr;
    if (!base || (base & 31) || index > limit ||
        __builtin_add_overflow(base, (uint64_t)index * 32, &addr)) {
        unsupported(s);
        return NULL;
    }
    return b200_translate(s, NULL, addr, 32, DMA_READ);
}

static bool image(B200* s, uint32_t handle, Texture* t) {
    const uint8_t* p = descriptor(s, s->context.image_pool, s->context.image_limit, handle & 0xfffff);
    if (!p) {
        return false;
    }
    uint32_t shape = ldl_le_p(p + 8), fmt = ldl_le_p(p + 12);
    uint32_t w = ldl_le_p(p + 16), h = ldl_le_p(p + 20);
    /* Component widths and counts in the Blackwell header. */
    static const struct {
        uint8_t bytes, channels;
    } formats[] = {
        [0x01] = {4, 4},
        [0x03] = {2, 4},
        [0x04] = {4, 2},
        [0x08] = {1, 4},
        [0x0c] = {2, 2},
        [0x0f] = {4, 1},
        [0x18] = {1, 2},
        [0x1b] = {2, 1},
        [0x1d] = {1, 1},
    };
    unsigned format = extract32(fmt, 16, 7);
    if (format >= ARRAY_SIZE(formats) || !formats[format].bytes) {
        return unsupported(s);
    }
    *t = (Texture){
        .base = ldq_le_p(p),
        .layout = fmt >> 28,
        .sources = fmt & 0xfff,
        .type = extract32(fmt, 12, 4),
        .bytes = formats[format].bytes,
        .channels = formats[format].channels,
        .height = 1,
    };
    if (t->layout == BUFFER) {
        if (shape >= INT32_MAX) {
            return unsupported(s);
        }
        t->width = shape + 1;
    } else {
        unsigned kind = extract32(w, 22, 4);
        if ((kind != 0 && kind != 1 && kind != 7) || h >> 17 ||
            (w & (1u << 21)) || shape >> 28) {
            return unsupported(s);
        }
        t->width = (w & 0x1ffff) + 1;
        t->height = (h & 0x1ffff) + 1;
        t->normalized = w & (1u << 17);
        if (t->layout == PITCH) {
            t->pitch = (shape & 0x1ffff) << 5;
            if (t->pitch < t->width * t->bytes * t->channels || (t->base & 31)) {
                return unsupported(s);
            }
        } else if (t->layout == BLOCK) {
            t->block_height = extract32(shape, 3, 3);
            if ((shape & 0x3fc7) || t->block_height > 5 || (t->base & 511)) {
                return unsupported(s);
            }
        } else {
            return unsupported(s);
        }
    }
    return true;
}

/* X is in bytes here, as for a surface instruction or copy engine. */
static uint8_t* address(B200* s, const Texture* t, uint64_t x, unsigned y,
                        unsigned bytes, DMAAccess access) {
    uint64_t offset = t->layout == BLOCK ? b200_block_offset(t->width * t->channels * t->bytes, t->block_height, x, y) : (uint64_t)y * t->pitch + x;
    uint64_t addr;
    if (__builtin_add_overflow(t->base, offset, &addr) || (addr & (bytes - 1))) {
        fault(s, AEMU_ACCEL_DEVICE_ERROR, bytes, t->base);
        return NULL;
    }
    return b200_global_ptr(s, addr, bytes, access);
}

static bool sampler(B200* s, uint32_t handle, Sampler* sam) {
    unsigned index = s->grid.linked_sampler ? handle & 0xfffff : handle >> 20;
    /* Linked pools share the image index range. The driver can leave
     * the independent sampler maximum at zero in that mode. */
    unsigned limit = s->grid.linked_sampler ? s->context.image_limit : s->context.sampler_limit;
    const uint8_t* p = descriptor(s, s->context.sampler_pool, limit, index);
    if (!p) {
        return false;
    }
    uint32_t mode = ldl_le_p(p), filter = ldl_le_p(p + 4);
    sam->mode[0] = mode & 7;
    sam->mode[1] = (mode >> 3) & 7;
    if (sam->mode[0] > BORDER || sam->mode[1] > BORDER ||
        ((filter & 7) != 1 && (filter & 7) != 2)) {
        return unsupported(s);
    }
    sam->linear = (filter & 7) == 2;
    for (unsigned i = 0; i < 4; ++i) {
        sam->border[i] = ldl_le_p(p + 16 + i * 4);
    }
    return true;
}

static int coord(int i, int extent, unsigned mode) {
    if ((unsigned)i < (unsigned)extent || mode == BORDER) {
        return i;
    }
    if (mode == CLAMP) {
        return i < 0 ? 0 : extent - 1;
    }
    int period = mode == WRAP ? extent : extent * 2;
    i %= period;
    if (i < 0) {
        i += period;
    }
    return i < extent ? i : period - 1 - i;
}

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static float float_value(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static bool texel(B200* s, const Texture* t, const Sampler* sam, int x, int y, uint32_t out[4]) {
    x = coord(x, t->width, sam->mode[0]);
    y = coord(y, t->height, sam->mode[1]);
    if ((unsigned)x >= t->width || (unsigned)y >= t->height) {
        memcpy(out, sam->border, sizeof(sam->border));
        return true;
    }
    unsigned size = t->channels * t->bytes;
    uint8_t* p = address(s, t, (uint64_t)x * size, y, size, DMA_READ);
    if (!p) {
        return false;
    }
    /* Selectors 0, 2..5, 6 and 7 mean zero, RGBA, integer one and
     * floating-point one respectively. */
    uint32_t values[8] = {[6] = 1, [7] = 0x3f800000};
    for (unsigned j = 0; j < t->channels; j++) {
        uint32_t v = ldn_le_p(p + j * t->bytes, t->bytes);
        int32_t sv = sextract32(v, 0, t->bytes * 8);
        switch (t->type) {
        case FP:
            if (t->bytes == 2) {
                v = b200_widen_half(v, &s->fp);
            } else if (t->bytes != 4) {
                return unsupported(s);
            }
            break;
        case UINT_DATA:
            break;
        case SINT_DATA:
            v = sv;
            break;
        case UNORM:
            v = float_bits(v / (t->bytes == 1 ? 255.f : 65535.f));
            break;
        case SNORM:
            v = float_bits(fmaxf(-1, sv / (t->bytes == 1 ? 127.f : 32767.f)));
            break;
        default:
            return unsupported(s);
        }
        values[2 + j] = v;
    }
    for (unsigned j = 0; j < 4; j++) {
        out[j] = values[(t->sources >> (3 * j)) & 7];
    }
    return true;
}

static bool sample(B200* s, const Texture* t, const Sampler* sam, float u, float v, uint32_t out[4]) {
    if (t->normalized) {
        u *= t->width;
        v *= t->height;
    }
    if (!isfinite(u) || !isfinite(v) || fabsf(u) >= 0x1p30f || fabsf(v) >= 0x1p30f) {
        return unsupported(s);
    }
    if (!sam->linear) {
        return texel(s, t, sam, floorf(u), floorf(v), out);
    }
    if (t->type == SINT_DATA || t->type == UINT_DATA) {
        return unsupported(s);
    }
    u -= 0.5f;
    v -= 0.5f;
    int x = floorf(u), y = floorf(v);
    /* CUDA texture filtering uses fixed-point weights with eight
     * fractional bits. The rounded weight can be exactly one. */
    float fx = roundf((u - x) * 256) / 256;
    float fy = roundf((v - y) * 256) / 256;
    float sum[4] = {0};
    for (int i = 0; i < 4; i++) {
        float weight = (i & 1 ? fx : 1 - fx) * (i & 2 ? fy : 1 - fy);
        uint32_t tap[4];
        if (!weight) {
            continue;
        }
        if (!texel(s, t, sam, x + (i & 1), y + (i >> 1), tap)) {
            return false;
        }
        for (unsigned j = 0; j < 4; j++) {
            sum[j] += weight * float_value(tap[j]);
        }
    }
    for (unsigned j = 0; j < 4; j++) {
        out[j] = float_bits(sum[j]);
    }
    return true;
}

bool b200_texture(B200* s, Warp* w, uint32_t mask, bool fetch) {
    uint32_t handle = uniform(w, s->lo >> 40);
    Texture t;
    Sampler sam = {.mode = {BORDER, BORDER}};
    if (!image(s, handle, &t) || (!fetch && !sampler(s, handle, &sam))) {
        return false;
    }
    unsigned xy = extract64(s->lo, 24, 8);
    unsigned dest[] = {extract64(s->lo, 16, 8), (uint8_t)s->hi};
    unsigned components = extract64(s->hi, 8, 4);
    unsigned count = ctpop32(components);
    if (!components || (count >= 2 && dest[0] == 254) || (count == 4 && dest[1] == 254) ||
        (!fetch && (xy == 254 || t.layout == BUFFER)) ||
        (t.type <= SNORM && t.bytes == 4)) {
        return unsupported(s);
    }
    /* All lanes read before any destination changes. In particular,
     * a replay must recover the original, possibly aliased coordinates. */
    uint32_t result[LANES][4];
    FOR_LANES(i, mask) {
        uint32_t a = reg(w, xy, i);
        if (fetch) {
            if (!texel(s, &t, &sam, (int32_t)a, 0, result[i])) {
                return false;
            }
        } else {
            float u = float_value(a), v = xy == 255 ? 0 : float_value(reg(w, xy + 1, i));
            if (!sample(s, &t, &sam, u, v, result[i])) {
                return false;
            }
        }
    }
    unsigned k = 0;
    for (unsigned j = 0; j < 4; j++) {
        if (components & (1u << j)) {
            unsigned rd = dest[k / 2];
            if (rd != 255) {
                FOR_LANES(i, mask) {
                    put(w, rd + k % 2, i, result[i][j]);
                }
            }
            k++;
        }
    }
    return true;
}

bool b200_surface(B200* s, Warp* w, uint32_t mask, bool store) {
    Texture t;
    if (!image(s, uniform(w, s->lo >> 40), &t)) {
        return false;
    }
    unsigned xy = extract64(s->lo, 24, 8);
    unsigned r = extract64(s->lo, store ? 32 : 16, 8);
    bool two = extract64(s->lo, 61, 2) == 3;
    unsigned mode = extract64(s->lo, 59, 2);
    unsigned type = extract64(s->hi, 9, 3);
    unsigned bytes = access_width(type);
    if (t.layout == BUFFER || !valid_reg_group(r, bytes) || mode == 3 || (two && xy == 254)) {
        return unsupported(s);
    }
    unsigned width = t.width * t.channels * t.bytes;
    if (width < bytes) {
        return unsupported(s);
    }
    uint8_t* mapped[LANES] = {0};
    FOR_LANES(i, mask) {
        int x = reg(w, xy, i), y = two && xy != 255 ? reg(w, xy + 1, i) : 0;
        if ((unsigned)x > width - bytes || (unsigned)y >= t.height) {
            if (mode == 2) {
                return fault(s, AEMU_ACCEL_DEVICE_ERROR, i, s->pc);
            }
            if (!mode) {
                continue;
            }
            x = coord(x, width - bytes + 1, CLAMP);
            y = coord(y, t.height, CLAMP);
        }
        mapped[i] = address(s, &t, x, y, bytes, store ? DMA_WRITE : DMA_READ);
        if (!mapped[i]) {
            return false;
        }
    }
    FOR_LANES(i, mask) {
        for (unsigned j = 0; j < bytes; j += 4) {
            unsigned rd = group_register(r, j);
            if (store) {
                if (mapped[i]) {
                    stn_le_p(mapped[i] + j, MIN(bytes, 4u), reg(w, rd, i));
                }
            } else {
                put(w, rd, i, mapped[i] ? load_word(mapped[i] + j, type) : 0);
            }
        }
    }
    return true;
}
