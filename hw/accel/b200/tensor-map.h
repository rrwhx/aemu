/* SM100 tensor map prefix shared by the guest driver and host adapter.
 * Byte arrays keep the DMA view independent of host alignment and endian. */
#ifndef AEMU_B200_TENSOR_MAP_H
#define AEMU_B200_TENSOR_MAP_H

#include "hw/core/registerfields.h"
#include "qemu/bswap.h"

enum {
    TMA_U32 = 2,
    TMA_F16 = 6,
    TMA_F32,
    TMA_F32_FTZ,
    TMA_F64,
    TMA_BF16,
    TMA_U4,
    TMA_U4_PAD,
    TMA_U6_PAD,
};

typedef struct B200TensorMap {
    uint8_t address[8], config[4];
    uint8_t stride[4][4], high[4];
    uint8_t bounds[5][4], steps[3];
    union {
        uint8_t box[5];
        struct {
            uint8_t channels, corners[4], pixels[4];
        } image;
    };
} B200TensorMap;

_Static_assert(sizeof(B200TensorMap) == 64, "SM100 tensor map prefix");

FIELD(TMAP, IMAGE, 0, 1)
FIELD(TMAP, RANK, 4, 3)
FIELD(TMAP, FORMAT, 7, 4)
FIELD(TMAP, INTERLEAVE, 11, 2)
FIELD(TMAP, SWIZZLE, 13, 2)
FIELD(TMAP, NAN_FILL, 15, 1)
FIELD(TMAP, TF32, 16, 1)
FIELD(TMAP, PROMOTION, 17, 2)
FIELD(TMAP, ATOM, 19, 2)
FIELD(TMAP, LARGE, 21, 1)

/* One contiguous unit may encode several elements, and only the global
 * payload contributes to the completion barrier's byte count. */
typedef struct TensorUnit {
    uint8_t elements, payload, shared;
} TensorUnit;

static inline TensorUnit b200_map_unit(unsigned format) {
    static const TensorUnit units[] = {
        {1, 1, 1},
        {1, 2, 2},
        {1, 4, 4},
        {1, 4, 4},
        {1, 8, 8},
        {1, 8, 8},
        [TMA_F16] = {1, 2, 2},
        [TMA_F32] = {1, 4, 4},
        [TMA_F32_FTZ] = {1, 4, 4},
        [TMA_F64] = {1, 8, 8},
        [TMA_BF16] = {1, 2, 2},
        [TMA_U4] = {2, 1, 1},
        [TMA_U4_PAD] = {16, 8, 16},
        [TMA_U6_PAD] = {16, 12, 16},
    };
    return format < ARRAY_SIZE(units) ? units[format] : (TensorUnit){0};
}

static inline uint64_t b200_map_stride(const B200TensorMap* map, unsigned i) {
    unsigned high = extract32(ldl_le_p(map->high), 4 * i, 4);
    return ((uint64_t)high << 36) | ((uint64_t)ldl_le_p(map->stride[i]) << 4);
}

static inline void b200_set_map_stride(B200TensorMap* map, unsigned i, uint64_t bytes) {
    stl_le_p(map->stride[i], bytes >> 4);
    stl_le_p(map->high, deposit32(ldl_le_p(map->high), 4 * i, 4, bytes >> 36));
}

#endif
