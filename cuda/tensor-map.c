/* CUDA 12 tensor maps use the same wire layout as native GB100 launches. */
#include "qemu/osdep.h"
#include "internal.h"
#include "hw/accel/b200/tensor-map.h"

static unsigned address_alignment(unsigned format, unsigned interleave) {
    return format >= TMA_U4_PAD || interleave == CU_TENSOR_MAP_INTERLEAVE_32B ? 32 : 16;
}

CUresult cuTensorMapReplaceAddress(CUtensorMap* map, void* address) {
    if (!map || (uintptr_t)map % 64) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    uint32_t config = ldl_le_p((uint8_t*)map + offsetof(B200TensorMap, config));
    unsigned align = address_alignment(FIELD_EX32(config, TMAP, FORMAT),
                                       FIELD_EX32(config, TMAP, INTERLEAVE));
    if ((uintptr_t)address % align) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    stq_le_p(map, (uintptr_t)address);
    return CUDA_SUCCESS;
}

static CUresult encode_map(CUtensorMap* map, CUtensorMapDataType type, unsigned rank,
                           void* address, const uint64_t* dims, const uint64_t* strides,
                           const unsigned* box, const unsigned* steps,
                           CUtensorMapInterleave interleave, CUtensorMapSwizzle swizzle,
                           CUtensorMapL2promotion promotion, CUtensorMapFloatOOBfill fill,
                           const int* lower, const int* upper, unsigned pixels) {
    static const uint8_t formats[] = {
        0,
        1,
        2,
        3,
        4,
        5,
        TMA_F16,
        TMA_F32,
        TMA_F64,
        TMA_BF16,
        TMA_F32_FTZ,
        TMA_F32,
        TMA_F32_FTZ,
        TMA_U4,
        TMA_U4_PAD,
        TMA_U6_PAD,
    };
    if (!map || (uintptr_t)map % 64 || !dims || !box || !steps || !strides ||
        !rank || rank > 5 || (unsigned)type >= ARRAY_SIZE(formats) || (unsigned)interleave > 2 ||
        (unsigned)swizzle > 6 || (unsigned)promotion > 3 || (unsigned)fill > 1) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    unsigned format = formats[type];
    unsigned align = address_alignment(format, interleave);
    unsigned swz = MIN((unsigned)swizzle, 3u);
    bool tf32 = type == CU_TENSOR_MAP_DATA_TYPE_TFLOAT32 ||
                type == CU_TENSOR_MAP_DATA_TYPE_TFLOAT32_FTZ;
    if ((uintptr_t)address % align || (interleave && rank < 3) ||
        (interleave == 2 && swizzle != CU_TENSOR_MAP_SWIZZLE_32B) ||
        (fill && (format < TMA_F16 || format >= TMA_U4)) ||
        (format == TMA_U4 && (dims[0] & 1)) ||
        (format >= TMA_U4_PAD && (dims[0] % 128 || box[0] != 128 || interleave ||
                                  (swizzle && swizzle != 3 && swizzle != 4 && !(format == TMA_U6_PAD && swizzle == 6))))) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if ((interleave || lower) && format >= TMA_U4) {
        return CUDA_ERROR_NOT_SUPPORTED;
    }

    B200TensorMap desc = {0};
    uint32_t config = FIELD_DP32(0, TMAP, RANK, rank - 1);
    config = FIELD_DP32(config, TMAP, FORMAT, format);
    config = FIELD_DP32(config, TMAP, INTERLEAVE, interleave);
    config = FIELD_DP32(config, TMAP, SWIZZLE, swz);
    config = FIELD_DP32(config, TMAP, ATOM, swizzle - swz);
    config = FIELD_DP32(config, TMAP, TF32, tf32);
    config = FIELD_DP32(config, TMAP, NAN_FILL, fill);
    config = FIELD_DP32(config, TMAP, PROMOTION, promotion);
    TensorUnit unit = b200_map_unit(format);
    unsigned width = box[0] / unit.elements * unit.shared;
    if (!interleave && (width % 16 || (swz && width > (16u << swz)) ||
                        (format == TMA_U4 && box[0] % 2))) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    uint32_t count = interleave ? 8u << interleave : unit.elements > 1 ? 0
                                                                       : unit.shared;
    /* R580 sets the large-tensor bit for spans of at least 128 KiB.
     * A dimension can contribute up to 72 bits before validation. */
    __uint128_t span = 0;
    uint16_t steps_word = 0;
    for (unsigned i = 0; i < rank; i++) {
        if (!dims[i] || dims[i] > (UINT64_C(1) << 32) ||
            !box[i] || box[i] > 256 || !steps[i] || steps[i] > 8) {
            return CUDA_ERROR_INVALID_VALUE;
        }
        if (i) {
            uint64_t bytes = strides[i - 1];
            if (bytes % align || bytes >= (UINT64_C(1) << 40)) {
                return CUDA_ERROR_INVALID_VALUE;
            }
            b200_set_map_stride(&desc, i - 1, bytes);
            span += (__uint128_t)(dims[i] - 1) * bytes;
        } else {
            span = dims[i] / unit.elements * unit.payload;
        }
        stl_le_p(desc.bounds[i], dims[i] - 1);
        desc.box[i] = box[i] - 1;
        steps_word |= (steps[i] - 1) << (3 * i);
        if (!lower) {
            count *= box[i] / steps[i];
        }
    }
    if (lower) {
        unsigned bits = 16 / (rank - 2);
        int limit = 1 << (bits - 1);
        uint32_t corners = 0;
        for (unsigned i = 0; i < rank - 2; i++) {
            if (lower[i] < -limit || lower[i] >= limit || upper[i] < -limit || upper[i] >= limit ||
                lower[i] >= (int64_t)dims[i + 1] + upper[i]) {
                return CUDA_ERROR_INVALID_VALUE;
            }
            corners = deposit32(corners, bits * i, bits, lower[i]);
            corners = deposit32(corners, 16 + bits * i, bits, upper[i]);
        }
        config = FIELD_DP32(config, TMAP, IMAGE, 1);
        desc.image.channels = box[0] - 1;
        stl_le_p(desc.image.corners, corners);
        stl_le_p(desc.image.pixels, pixels - 1);
        count = width * pixels;
    }
    config = FIELD_DP32(config, TMAP, LARGE, span >= (128u << 10));
    stw_le_p(desc.steps, steps_word);
    stq_le_p(desc.address, (uintptr_t)address);
    stl_le_p(desc.config, config);
    /* Publish only after validation, including the driver metadata that
     * follows the hardware's 64-byte descriptor. */
    memset(map, 0, sizeof(*map));
    memcpy(map, &desc, sizeof(desc));
    stl_le_p(&map->opaque[8], count);
    stl_le_p(&map->opaque[9], swz ? 128u << swz : 16);
    return CUDA_SUCCESS;
}

CUresult cuTensorMapEncodeTiled(CUtensorMap* map, CUtensorMapDataType type, cuuint32_t rank,
                                void* address, const cuuint64_t* dims, const cuuint64_t* strides,
                                const cuuint32_t* box, const cuuint32_t* steps,
                                CUtensorMapInterleave interleave, CUtensorMapSwizzle swizzle,
                                CUtensorMapL2promotion promotion, CUtensorMapFloatOOBfill fill) {
    return encode_map(map, type, rank, address, dims, strides, box, steps,
                      interleave, swizzle, promotion, fill, NULL, NULL, 0);
}

CUresult cuTensorMapEncodeIm2col(CUtensorMap* map, CUtensorMapDataType type, cuuint32_t rank,
                                 void* address, const cuuint64_t* dims, const cuuint64_t* strides,
                                 const int* lower, const int* upper, cuuint32_t channels,
                                 cuuint32_t pixels, const cuuint32_t* steps,
                                 CUtensorMapInterleave interleave, CUtensorMapSwizzle swizzle,
                                 CUtensorMapL2promotion promotion, CUtensorMapFloatOOBfill fill) {
    if (!lower || !upper || rank < 3 || rank > 5 || !pixels || pixels > 1024) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    const unsigned box[] = {channels, 1, 1, 1, 1};
    return encode_map(map, type, rank, address, dims, strides, box, steps,
                      interleave, swizzle, promotion, fill, lower, upper, pixels);
}
