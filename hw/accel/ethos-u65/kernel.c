/* Functional integer datapath for the single-core Ethos-U65-256. */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "u65.h"

enum { POOL_MAX,
       POOL_AVERAGE,
       POOL_SUM };
enum { EW_MUL,
       EW_ADD,
       EW_SUB,
       EW_MIN,
       EW_MAX,
       EW_LRELU,
       EW_ABS,
       EW_CLZ,
       EW_SHR,
       EW_SHL };
enum { ROUND_TFL,
       ROUND_TRUNCATE,
       ROUND_NATURAL };

static unsigned element_size(const FeatureMap* m, bool output) {
    return 1u << ((m->precision >> (output ? 1 : 2)) & 3);
}

static unsigned activation_size(const KernelConfig* cfg) {
    unsigned range = cfg->activation >> 12;
    return range ? (range == 5 ? 2 : 1) : element_size(&cfg->output, true);
}

static int32_t parameter(const FeatureMap* m, uint16_t raw) {
    return m->precision & 1 ? (int16_t)raw : (int32_t)raw;
}

/* A transfer may straddle a pair of tile boundaries. Left and right
 * columns have independent split heights. Strides are signed 48-bit. */
static uint8_t* element(EthosU65* s, const FeatureMap* m, unsigned channel,
                        unsigned x, unsigned y, unsigned c, unsigned size) {
    unsigned tile = x >= m->width;
    if (tile) {
        x -= m->width;
    }
    if (y >= m->height[tile]) {
        y -= m->height[tile];
        tile += 2;
    }
    __int128 offset = m->base[tile] + (__int128)y * m->stride_y;
    if (m->precision & 0x40) {
        offset += (__int128)(c / 16) * m->stride_c + (x * 16 + c % 16) * size;
    } else {
        offset += (__int128)x * m->stride_x + c * size;
    }
    return u65_access(s, channel, m->region,
                      offset < 0 || offset > UINT64_MAX ? UINT64_MAX : (uint64_t)offset, size);
}

static bool load(EthosU65* s, const FeatureMap* m, unsigned x, unsigned y,
                 unsigned c, int64_t* value) {
    unsigned size = element_size(m, false);
    uint8_t* p = element(s, m, READ_IFM, x, y, c, size);
    if (!p) {
        return false;
    }
    bool sign = m->precision & 1;
    switch (size) {
    case 1:
        *value = sign ? (int8_t)*p : (int)*p;
        break;
    case 2:
        *value = sign ? ldsw_le_p(p) : lduw_le_p(p);
        break;
    default:
        *value = (int32_t)ldl_le_p(p);
        break;
    }
    *value -= parameter(m, m->zero);
    return true;
}

static int64_t clip(int64_t value, int64_t lo, int64_t hi) {
    return MAX(lo, MIN(value, hi));
}

/* Scale before the OFM zero point and activation clamp. Double rounding
 * rounds the high product first, then divides by the remaining power of
 * two with ties away from zero. Keep the 40 x 32 bit product intact. */
static int64_t scale_value(int64_t value, uint64_t scale, unsigned rounding) {
    unsigned shift = scale >> 32;
    __int128 p = (__int128)value * (uint32_t)scale;
    if (rounding == ROUND_TRUNCATE) {
        p /= (__int128)1 << shift;
    } else if (shift) {
        bool twice = rounding == ROUND_TFL && shift > 31;
        if (twice) {
            p = (p + (1u << 30)) >> 31;
            shift -= 31;
        }
        p = (p + ((__int128)1 << (shift - 1)) - (twice && p < 0)) >> shift;
    }
    return p < INT32_MIN ? INT32_MIN : p > INT32_MAX ? INT32_MAX
                                                     : (int64_t)p;
}

static bool requantize(EthosU65* s, int64_t* value) {
    KernelConfig* cfg = &s->config;
    uint64_t scale = cfg->ofm_scale;
    if (!(cfg->output.precision & 0x100)) {
        /* Each output channel has an 80-bit little-endian record. */
        const Buffer* b = &cfg->bias;
        unsigned pos = 10 * s->kernel.c;
        if (pos + 10 > b->length) {
            return false;
        }
        uint8_t* p = u65_access(s, READ_SCALE, b->region, b->offset + pos, 10);
        if (!p || p[9] > 63) {
            return false;
        }
        *value += (int64_t)(ldq_le_p(p) << 24) >> 24;
        scale = (uint32_t)ldl_le_p(p + 5) | ((uint64_t)p[9] << 32);
    }
    *value = scale_value(*value, scale, cfg->output.precision >> 14);
    return true;
}

static bool store(EthosU65* s, int64_t value) {
    const KernelConfig* cfg = &s->config;
    const FeatureMap* m = &cfg->output;
    const Kernel* k = &s->kernel;
    unsigned size = element_size(m, true);
    unsigned act = cfg->activation & 0xfff;
    unsigned range = cfg->activation >> 12;
    unsigned bits = activation_size(cfg) * 8;
    bool sign = range ? range != 2 : m->precision & 1;
    int64_t lo = sign ? -(INT64_C(1) << (bits - 1)) : 0;
    int64_t hi = lo + (INT64_C(1) << bits) - 1;

    if (act == 3 || act == 4) {
        /* Approximate the hardwired interpolation table in real values. */
        double arg = clip(value, -0x60000, 0x60000) / 12288.0;
        double result = act == 3 ? tanh(arg) : 1.0 / (1.0 + exp(-arg));
        value = llround(ldexp(result, bits - (act == 3)));
    }
    value += sign ? (int16_t)m->zero : (int)m->zero;
    if (bits <= 16) {
        value = clip(value, sign ? (int16_t)cfg->minimum : (int)cfg->minimum,
                     sign ? (int16_t)cfg->maximum : (int)cfg->maximum);
    }
    value = clip(value, lo, hi);
    if (act >= 16) {
        const uint8_t* lut = s->shram + U65_LUT + (act - 16) * 256;
        unsigned index = value - lo;
        if (bits == 8) {
            /* A narrowed index can select a full 32-bit result, e.g.
             * Vela's exponential table in quantized softmax. */
            switch (size) {
            case 1:
                value = lut[index];
                break;
            case 2:
                value = lduw_le_p(lut + 2 * index);
                break;
            default:
                value = ldl_le_p(lut + 4 * index);
                break;
            }
        } else {
            const uint8_t* p = lut + (index >> 7) * 4;
            int slope = ldsw_le_p(p + 2);
            value = ldsw_le_p(p) + ((slope * (int)(index & 127) + 64) >> 7);
        }
    }
    uint8_t* p = element(s, m, WRITE_OFM, k->x, k->y, k->c, size);
    if (!p) {
        return false;
    }
    switch (size) {
    case 1:
        *p = value;
        break;
    case 2:
        stw_le_p(p, value);
        break;
    default:
        stl_le_p(p, value);
        break;
    }
    return true;
}

static bool elementwise(EthosU65* s) {
    const KernelConfig* cfg = &s->config;
    const Kernel* k = &s->kernel;
    const FeatureMap *a_map = &cfg->input, *b_map = &cfg->input2;
    unsigned bc = cfg->broadcast, round = cfg->output.precision >> 14;
    int64_t a, b = 0, value;
    uint64_t scale = cfg->ofm_scale;
    unsigned size = element_size(a_map, false);
    if (!load(s, a_map, k->x, k->y, k->c, &a)) {
        return false;
    }
    if (k->mode <= EW_MAX || k->mode >= EW_SHR) {
        if (bc & 128) {
            b = parameter(b_map, cfg->scalar) - parameter(b_map, b_map->zero);
        } else if (!load(s, b_map, bc & 2 ? 0 : k->x, bc & 1 ? 0 : k->y,
                         bc & 4 ? 0 : k->c, &b)) {
            return false;
        }
        if (bc & 64) {
            int64_t tmp = a;
            a = b;
            b = tmp;
        }
    }
    if (size == 4) {
        scale = (scale & ~UINT64_C(0xffffffff)) | 1;
    }
    switch (k->mode) {
    case EW_MUL:
        value = scale_value(a * b, scale, round);
        break;
    case EW_ADD:
    case EW_SUB:
        if (size != 4 && activation_size(cfg) != 4) {
            unsigned mode = (a_map->precision >> 8) & 3;
            if (!mode) {
                a *= (uint16_t)cfg->a_scale;
                b *= (uint16_t)cfg->b_scale;
            } else {
                int factor = 1 << (size == 1 ? 19 : 14);
                unsigned input_round = a_map->precision >> 14;
                a = mode == 1 ? scale_value(a, cfg->a_scale, input_round) : a * factor;
                b = mode == 2 ? scale_value(b, cfg->a_scale, input_round) : b * factor;
            }
        }
        value = scale_value(k->mode == EW_ADD ? a + b : a - b, scale, round);
        break;
    case EW_MIN:
        value = MIN(a, b);
        break;
    case EW_MAX:
        value = MAX(a, b);
        break;
    case EW_LRELU:
        value = a >= 0 ? a : scale_value(a, scale, round);
        break;
    case EW_ABS:
        value = scale_value(a < 0 ? -a : a, scale, round);
        break;
    case EW_CLZ:
        value = (uint32_t)a ? __builtin_clz((uint32_t)a) : 32;
        break;
    case EW_SHR:
        if (b < 0 || b >= 32) {
            return false;
        }
        /* The input is int32. The variable right shift itself is the
         * rounding divide, without a preceding high-product rounding. */
        if (b && round == ROUND_TFL) {
            value = (a + (INT64_C(1) << (b - 1)) - (a < 0)) >> b;
        } else {
            value = scale_value(a, (uint64_t)b << 32 | 1, round);
        }
        value = scale_value(value, scale, round);
        break;
    case EW_SHL:
        if (b < 0 || b >= 32) {
            return false;
        }
        value = (int32_t)((uint32_t)a << b);
        break;
    default:
        return false;
    }
    return store(s, value);
}

static unsigned roundup_to(unsigned n, unsigned multiple) {
    return ((n + multiple - 1) / multiple) * multiple;
}

static unsigned row_area(const Kernel* k, unsigned width, unsigned height) {
    unsigned whole = width / k->split_x, tail = width % k->split_x;
    return whole * roundup_to(k->split_x * height, k->align) +
           roundup_to(tail * height, k->align);
}

/* The hardware walks padded subkernels inside input and output depth
 * blocks. Compute offsets in that layout directly, avoiding a second
 * expanded OHWI copy. A U65-256 ublock has eight channels. */
static bool weights_init(EthosU65* s) {
    Kernel* k = &s->kernel;
    KernelConfig* cfg = &s->config;
    bool part = cfg->stride & 4, dw = s->operation == OP_DEPTHWISE;
    bool wide = element_size(&cfg->input, false) == 2;
    unsigned split = cfg->stride & 32 ? 4 : 8;
    if (!cfg->block_depth || (part && dw) || !cfg->weight.length ||
        cfg->weight.length > (32u << 20) || (cfg->weight.length & 15)) {
        return false;
    }
    k->split_x = split / k->dx;
    k->split_y = split / k->dy;
    k->align = part ? (wide ? 2 : 4) : dw ? 4
                                          : 1;
    k->block = dw ? 1 : part || wide ? 16
                                     : 32;
    k->padded_depth = roundup_to(k->inputs, part ? 8 : k->block);
    k->padded_area = (k->kh / k->split_y) * row_area(k, k->kw, k->split_y) +
                     row_area(k, k->kw, k->kh % k->split_y);
    unsigned full = cfg->depth / cfg->block_depth;
    unsigned padded_ofm = full * roundup_to(cfg->block_depth, 8) +
                          roundup_to(cfg->depth % cfg->block_depth, 8);
    uint64_t count = (uint64_t)padded_ofm * k->padded_depth * k->padded_area;
    if (!count || count > (16u << 20)) {
        return false;
    }
    k->count = count;
    k->decoder = calloc(1, sizeof(*k->decoder));
    k->weights = calloc(count, sizeof(*k->weights));
    return k->decoder && k->weights;
}

static size_t weight_index(const KernelConfig* cfg, const Kernel* k) {
    unsigned out = k->c / cfg->block_depth;
    unsigned oc = k->c % cfg->block_depth;
    unsigned ob = roundup_to(MIN(cfg->block_depth, cfg->depth - out * cfg->block_depth), 8);
    unsigned ic = k->i % k->block;
    unsigned ib = MIN(k->block, k->padded_depth - (k->i - ic));
    unsigned x0 = k->kx / k->split_x * k->split_x;
    unsigned y0 = k->ky / k->split_y * k->split_y;
    unsigned w = MIN(k->kw - x0, k->split_x), h = MIN(k->kh - y0, k->split_y);
    unsigned prev = (y0 / k->split_y) * row_area(k, k->kw, k->split_y) + row_area(k, x0, h);
    unsigned area = roundup_to(w * h, k->align), xy = (k->ky - y0) * w + (k->kx - x0);
    size_t base = (size_t)out * roundup_to(cfg->block_depth, 8) * k->padded_depth * k->padded_area;
    base += ob * ((k->i - ic) * k->padded_area + ib * prev);
    if (k->block == 1) {
        return base + ((oc / 8) * area + xy) * 8 + oc % 8;
    }
    unsigned block;
    if (cfg->stride & 4) {
        block = ((ic / 8) * (ob / 8) + oc / 8) * area + xy;
    } else {
        block = ((oc / 8) * area + xy) * (ib / 8) + ic / 8;
    }
    return base + block * 64 + (oc % 8) * 8 + ic % 8;
}

static bool valid_map(const FeatureMap* m, bool output, bool scalar) {
    unsigned size = element_size(m, output);
    unsigned allowed = output ? 0xc147 : 0xc34d;
    if ((!scalar && (!m->width || !m->height[0])) || (m->precision & ~allowed)) {
        return false;
    }
    switch (size) {
    case 1:
        if (m->precision & 1) {
            return (int16_t)m->zero >= INT8_MIN && (int16_t)m->zero <= INT8_MAX;
        }
        return m->zero <= UINT8_MAX;
    case 2:
        return m->precision & 1;
    case 4:
        /* A forced pre-LUT clip range can carry a nonzero zero point. */
        return (m->precision & 1) && (output || !m->zero);
    default:
        return false;
    }
}

static bool valid_elementwise(const KernelConfig* cfg, unsigned mode) {
    unsigned input = element_size(&cfg->input, false);
    unsigned output = element_size(&cfg->output, true);
    if (cfg->depth != cfg->in_depth || ((cfg->input.precision >> 8) & 3) == 3) {
        return false;
    }
    if (mode <= EW_MAX || mode >= EW_SHR) {
        bool scalar = cfg->broadcast & 128;
        if ((scalar && input == 4) || !valid_map(&cfg->input2, false, scalar) ||
            ((cfg->input2.precision ^ cfg->input.precision) & 0xd)) {
            return false;
        }
    }
    switch (mode) {
    case EW_MUL:
    case EW_ADD:
    case EW_SUB:
        return true;
    case EW_MIN:
    case EW_MAX:
    case EW_ABS:
    case EW_LRELU:
        return input < 4 && input == output &&
               !((cfg->input.precision ^ cfg->output.precision) & 1);
    case EW_CLZ:
    case EW_SHL:
        return input == 4 && output == 4;
    case EW_SHR:
        return input == 4 && (output == 1 || output == 4);
    default:
        return false;
    }
}

bool u65_kernel_start(EthosU65* s, unsigned mode) {
    Kernel* k = &s->kernel;
    KernelConfig* cfg = &s->config;
    unsigned act = cfg->activation & 0xfff, range = cfg->activation >> 12;
    if (!cfg->width || !cfg->height || !cfg->depth || !cfg->in_depth ||
        !valid_map(&cfg->input, false, false) || !valid_map(&cfg->output, true, false) ||
        (cfg->output.precision >> 14) == 3 ||
        (cfg->input.precision & 0x4000) ||
        (element_size(&cfg->output, true) == 4 && cfg->output.zero && !range) ||
        (range && range != 2 && range != 3 && range != 5)) {
        return false;
    }
    if (act) {
        unsigned size = activation_size(cfg);
        unsigned entries = size == 2 ? 8 : element_size(&cfg->output, true);
        if (size == 4 || (act != 3 && act != 4 && (act < 16 || act > 24 - entries))) {
            return false;
        }
    }
    k->mode = mode;
    if (s->operation == OP_ELEMENTWISE) {
        return valid_elementwise(cfg, mode);
    }
    bool pool = s->operation == OP_POOL;
    unsigned stride = cfg->stride;
    unsigned w = cfg->kw_m1 + 1, h = cfg->kh_m1 + 1;
    k->sx = 1 + (stride & 1) + ((stride >> 5) & 14);
    k->sy = 1 + ((stride >> 1) & 1) + ((stride >> 8) & 14);
    k->dx = 1 + ((stride >> 3) & 1);
    k->dy = 1 + ((stride >> 4) & 1);
    if (mode > (pool ? POOL_SUM : 0) || h > (pool ? 256 : 64) ||
        w * h > (pool ? 65536 : 4096) || k->sx > 3 || k->sy > 3 ||
        cfg->kw_m1 % k->dx || cfg->kh_m1 % k->dy) {
        return false;
    }
    unsigned width = (cfg->width - 1) * k->sx + w;
    unsigned height = (cfg->height - 1) * k->sy + h;
    unsigned pad_x = cfg->left + cfg->right, pad_y = cfg->top + cfg->bottom;
    unsigned limit = cfg->upscale ? 131072 : 65536;
    bool reduce = pool && mode == POOL_SUM;
    if (width <= pad_x || height <= pad_y || width - pad_x > limit || height - pad_y > limit ||
        (!reduce && element_size(&cfg->input, false) == 4) ||
        (s->operation != OP_CONV && cfg->depth != (reduce ? 1 : cfg->in_depth)) ||
        (reduce && (cfg->upscale || pad_x || pad_y || w != 1 || h != 1 ||
                    element_size(&cfg->output, true) != 4)) ||
        (pool && mode == POOL_AVERAGE && (pad_x || pad_y) && (w > 8 || h > 8))) {
        return false;
    }
    k->ifm_width = width - pad_x;
    k->ifm_height = height - pad_y;
    k->kw = cfg->kw_m1 / k->dx + 1;
    k->kh = cfg->kh_m1 / k->dy + 1;
    k->inputs = s->operation == OP_CONV || (pool && mode == POOL_SUM) ? cfg->in_depth : 1;
    return pool || weights_init(s);
}

static bool accumulate(EthosU65* s) {
    Kernel* k = &s->kernel;
    const KernelConfig* cfg = &s->config;
    bool pool = s->operation == OP_POOL;
    unsigned x = k->x * k->sx + k->kx * k->dx - cfg->left;
    unsigned y = k->y * k->sy + k->ky * k->dy - cfg->top;
    if (x < k->ifm_width && y < k->ifm_height) {
        unsigned c = s->operation == OP_CONV || (pool && k->mode == POOL_SUM) ? k->i : k->c;
        int64_t a = 0;
        if (cfg->upscale != 2 || !((x | y) & 1)) {
            if (cfg->upscale) {
                x /= 2;
                y /= 2;
            }
            if (!load(s, &cfg->input, x, y, c, &a)) {
                return false;
            }
        }
        if (!pool) {
            size_t index = weight_index(cfg, k);
            if (index >= k->count) {
                return false;
            }
            k->acc += a * k->weights[index];
        } else if (k->mode == POOL_MAX) {
            k->acc = k->samples ? MAX(k->acc, a) : a;
        } else {
            k->acc += a;
        }
        k->samples++;
    }
    return true;
}

static bool finish_window(EthosU65* s) {
    Kernel* k = &s->kernel;
    const KernelConfig* cfg = &s->config;
    int64_t result = k->acc;
    bool pool = s->operation == OP_POOL;
    bool padded = cfg->left || cfg->right || cfg->top || cfg->bottom;
    if (pool && k->mode == POOL_AVERAGE && padded) {
        if (!k->samples) {
            return false;
        }
        int64_t half = k->samples / 2;
        result = (result + (result < 0 ? -half : half)) / k->samples;
    } else if ((!pool || k->mode != POOL_MAX) && !requantize(s, &result)) {
        return false;
    }
    k->acc = 0;
    k->samples = 0;
    return store(s, result);
}

/* Keep cursors inside both the output feature map and the accumulation
 * window. A timer callback never has to finish a whole convolution. */
bool u65_kernel_step(EthosU65* s) {
    Kernel* k = &s->kernel;
    const KernelConfig* cfg = &s->config;
    if (k->decoder) {
        const Buffer* b = &cfg->weight;
        const uint8_t* p = u65_access(s, READ_WEIGHT, b->region, b->offset, b->length);
        if (!p) {
            return false;
        }
        MlwResult ret = u65_mlw_decode(k->decoder, p, b->length, k->weights, k->count);
        if (ret == MLW_DONE) {
            free(k->decoder);
            k->decoder = NULL;
        }
        return ret != MLW_ERROR;
    }
    for (unsigned budget = 0; budget < 4096; budget++) {
        if (s->operation == OP_ELEMENTWISE) {
            if (!elementwise(s)) {
                return false;
            }
        } else {
            if (!accumulate(s)) {
                return false;
            }
            if (++k->i < k->inputs) {
                continue;
            }
            k->i = 0;
            if (++k->kx < k->kw) {
                continue;
            }
            k->kx = 0;
            if (++k->ky < k->kh) {
                continue;
            }
            k->ky = 0;
            if (!finish_window(s)) {
                return false;
            }
        }
        if (++k->c == cfg->depth) {
            k->c = 0;
            if (++k->x == cfg->width) {
                k->x = 0;
                if (++k->y == cfg->height) {
                    s->operation = 0;
                    break;
                }
            }
        }
    }
    return true;
}
