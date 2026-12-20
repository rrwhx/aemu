#ifndef AEMU_ETHOS_U65_H
#define AEMU_ETHOS_U65_H

#include "hw/accel/accelerator.h"
#include "mlw.h"

/* Ethos-U65 TRM 102023_0000_06, tables 4-110 and 4-111. */
enum {
    OP_STOP = 0,
    OP_IRQ = 1,
    OP_CONV = 2,
    OP_DEPTHWISE = 3,
    OP_POOL = 5,
    OP_ELEMENTWISE = 6,
    OP_DMA = 0x10,
    OP_DMA_WAIT = 0x11,
    OP_KERNEL_WAIT = 0x12,
    OP_PMU_MASK = 0x13,
};

enum {
    ST_RUNNING = 1,
    ST_IRQ = 2,
    ST_BUS_ERROR = 4,
    ST_PARSE_ERROR = 16,
    ST_END = 32,
    ST_PMU_IRQ = 64,
};

enum {
    READ_CMD,
    READ_IFM,
    READ_WEIGHT,
    READ_SCALE,
    READ_DMA,
    WRITE_OFM = 8,
    WRITE_DMA = 9,
};

enum { U65_SHRAM = 48 * 1024,
       U65_LUT = U65_SHRAM - 2048 };

typedef struct FeatureMap {
    uint64_t base[4];
    int64_t stride_x, stride_y, stride_c;
    uint32_t height[2], width;
    uint16_t region, precision, zero;
} FeatureMap;

typedef struct DmaPort {
    uint64_t offset;
    uint16_t region;
} DmaPort;

typedef struct Dma {
    DmaPort src, dst;
    uint64_t length, skip[2];
    uint16_t size[2];
    /* Cursor in the active transfer. */
    uint64_t pos, src_pos, dst_pos;
    uint32_t row, plane;
} Dma;

typedef struct Buffer {
    uint64_t offset;
    uint32_t length;
    uint16_t region;
} Buffer;

typedef struct KernelConfig {
    FeatureMap input, input2, output;
    uint16_t top, left, right, bottom, upscale;
    uint16_t broadcast, scalar;
    uint32_t in_depth, width, height, depth, block_depth;
    uint16_t kw_m1, kh_m1, stride;
    uint16_t activation, minimum, maximum;
    uint64_t ofm_scale, a_scale, b_scale;
    Buffer weight, bias;
} KernelConfig;

typedef struct Kernel {
    unsigned mode, kw, kh, sx, sy, dx, dy, inputs;
    unsigned ifm_width, ifm_height;
    unsigned x, y, c, kx, ky, i;
    int64_t acc;
    unsigned samples;
    /* Ublock layout and current MLW stream. */
    unsigned split_x, split_y, align, block, padded_depth, padded_area;
    size_t count;
    MlwDecoder* decoder;
    int16_t* weights;
} Kernel;

typedef struct Pmu {
    uint64_t cycles;
    uint32_t control, count, overflow, enable, axi;
    uint32_t counters[4], events[4];
    bool masked;
} Pmu;

typedef struct EthosU65 {
    AccelDevice parent;
    uint32_t status, cmd, reset, lock;
    uint64_t qbase, base[8];
    uint32_t qread, qsize, qconfig, regioncfg, axi[4];
    uint32_t operation;
    Pmu pmu;
    Dma dma;
    KernelConfig config;
    Kernel kernel;
    uint8_t shram[U65_SHRAM];
} EthosU65;

uint8_t* u65_access(EthosU65* s, unsigned channel, unsigned region,
                    uint64_t offset, uint64_t size);
bool u65_kernel_start(EthosU65* s, unsigned mode);
bool u65_kernel_step(EthosU65* s);

#endif
