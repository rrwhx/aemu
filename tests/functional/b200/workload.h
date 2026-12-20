/* Host and guest workloads share a single GPU-visible allocation.
 * Reference calculations use integer arithmetic. */
#include "aemu/b200.h"

typedef struct Buffers {
    _Alignas(256) uint32_t qmd[AEMU_B200_QMD_SIZE / 4];
    _Alignas(64) uint32_t cb[256];
    AemuB200Launch launch;
    uint32_t complete;
    uint32_t push[64];
    _Alignas(8) uint64_t fifo[4];
    _Alignas(64) uint32_t src[2048], other[2048], result[2048];
    _Alignas(16) uint8_t image[128 * 1024];
} Buffers;

static volatile Buffers* buf;
static uint64_t gpu_base;

#define VA(field) (gpu_base + offsetof(Buffers, field))

/* Our inputs and dot products are exactly representable as multiples of 1/4. */
static uint32_t quarters(int value) {
    if (!value) {
        return 0;
    }
    unsigned n = value < 0 ? -value : value;
    unsigned msb = 0;
    for (unsigned x = n; x > 1; x >>= 1) {
        msb++;
    }
    return (value < 0 ? 0x80000000u : 0) | ((msb + 125) << 23) |
           ((n << (23 - msb)) & 0x7fffff);
}

static void set_args(uint64_t a, uint64_t b, uint32_t n) {
    const uint64_t args[] = {VA(result), a, b};
    for (unsigned i = 0; i < 3; i++) {
        buf->cb[224 + i * 2] = args[i];
        buf->cb[225 + i * 2] = args[i] >> 32;
    }
    buf->cb[230] = n;
}

static void configure(unsigned groups, unsigned threads) {
    buf->cb[0x360 / 4] = threads;
    buf->cb[0x364 / 4] = buf->cb[0x368 / 4] = 1;
    buf->cb[0x370 / 4] = groups;
    buf->cb[0x374 / 4] = buf->cb[0x378 / 4] = 1;
    for (unsigned i = 0; i < 2048; i++) {
        buf->result[i] = 0xdeadbeef;
    }
}

static void vectors(unsigned n, unsigned scale, bool check) {
    for (unsigned i = 0; i < n; i++) {
        int a = (int)(i % 127) - 61, b = (int)(i % 109) - 67;
        if (check) {
            CHECK(buf->result[i] == quarters(a * (int)scale + b));
        } else {
            buf->src[i] = quarters(a);
            buf->other[i] = quarters(b);
        }
    }
    if (check) {
        CHECK(buf->result[n] == 0xdeadbeef);
    }
}

static int left(unsigned row, unsigned k) {
    return (int)((row * 3 + k * 7 + k / 5) % 5) - 2;
}

static int right(unsigned k, unsigned col) {
    return (int)((col + k * 3 + k / 3) % 5) - 2;
}

static uint32_t pack(int v, unsigned bits, bool alt) {
    unsigned sign = v < 0, mag = sign ? -v : v;
    unsigned one = bits == 4 ? 2 : bits == 8 ? (alt ? 0x3c : 0x38)
                                             : (alt ? 0x3f80 : 0x3c00);
    unsigned step = bits == 4 ? 2 : bits == 8 ? (alt ? 4 : 8)
                                              : (alt ? 128 : 1024);
    return (sign << (bits - 1)) | (!mag ? 0 : mag == 1 ? one
                                                       : one + step);
}

static void warp_tile(void) {
    for (unsigned lane = 0; lane < 32; lane++) {
        unsigned row = lane / 4, k = lane % 4 * 2;
        for (unsigned i = 0; i < 4; i++) {
            unsigned x = row + (i % 2) * 8, y = k + (i / 2) * 8;
            buf->src[lane * 4 + i] = pack(left(x, y), 16, false) |
                                     (pack(left(x, y + 1), 16, false) << 16);
        }
        for (unsigned i = 0; i < 2; i++) {
            unsigned x = k + 8 * i;
            buf->other[lane * 2 + i] = pack(right(x, row), 16, false) |
                                       (pack(right(x + 1, row), 16, false) << 16);
        }
    }
}

enum TileFormat { PLAIN,
                  INTEGER,
                  NVFP4,
                  MXFP4,
                  MXFP8 };

static void verify_tile(unsigned rows, unsigned k, enum TileFormat format) {
    for (unsigned i = 0; i < rows; i++) {
        for (unsigned j = 0; j < 8; j++) {
            int v = 0;
            for (unsigned z = 0; z < k; z++) {
                /* Combined NVFP4 scales in quarters, by 16-element K block. */
                int factor = 4;
                if ((format == MXFP8 || format == MXFP4) && z < 32) {
                    factor <<= i / 32 + j % 2;
                } else if (format == NVFP4) {
                    if (z < 16) {
                        factor <<= i / 32 + j % 2;
                    } else if (z >= 32) {
                        factor = z < 48 ? 16 : 1;
                    }
                }
                v += left(i, z) * right(z, j) * factor;
            }
            unsigned at = rows == 16 ? (i % 8 * 4 + j / 2) * 4 + i / 8 * 2 + j % 2 : i * 8 + j;
            CHECK(buf->result[at] == (format == INTEGER ? (uint32_t)(v / 4) : quarters(v)));
        }
    }
}

#ifdef B200_CUBIN
static void prepare_kernel(const char* name, unsigned bytes, unsigned params,
                           unsigned groups, unsigned threads) {
    volatile AemuB200Launch* launch = &buf->launch;
    launch->image = VA(image);
    launch->image_bytes = bytes;
    launch->params = VA(cb) + 0x380;
    launch->param_bytes = params;
    launch->grid[0] = groups;
    launch->block[0] = threads;
    for (unsigned i = 1; i < 3; i++) {
        launch->grid[i] = launch->block[i] = 1;
    }
    unsigned pos = 0;
    do {
        launch->name[pos] = name[pos];
    } while (name[pos++]);
}

static void module_kernel(const char* name, unsigned bytes, unsigned params,
                          unsigned groups, unsigned threads, unsigned error) {
    prepare_kernel(name, bytes, params, groups, threads);
    command(VA(launch), AEMU_B200_CUBIN, 1, error);
}

static void tensor_tile(unsigned bytes, enum TileFormat format, unsigned bits, bool alt_a, bool alt_b) {
    /* Two non-swizzled 16-byte K planes per operand. */
    unsigned k = 256 / bits;
    for (unsigned i = 0; i < 2048; i++) {
        unsigned row = (i / 4) % 128, first = (i / 512 % 2) * (k / 2) + (i % 4) * (32 / bits);
        uint32_t word = 0;
        for (unsigned j = 0; j < 32 / bits; j++) {
            int v = i < 1024 ? left(row, first + j) : right(first + j, row);
            uint32_t value = format == INTEGER ? (uint8_t)v : pack(v, bits, i < 1024 ? alt_a : alt_b);
            word |= value << (bits * j);
        }
        buf->src[i] = word;
    }
    unsigned desc = (8 << 24) | (1 << 17);
    const char* kernel = bits == 16 ? "tensor" : "narrow";
    desc |= (alt_a << 7) | (alt_b << 10);
    switch (format) {
    case INTEGER:
        kernel = "integer";
        desc |= 2 << 4;
        break;
    case NVFP4:
        kernel = "scaled";
        desc |= 0x480;
        break;
    case MXFP4:
        kernel = "mx4";
        desc |= 0x800480;
        break;
    case MXFP8:
        kernel = "mx8";
        desc |= 0x800000;
        break;
    case PLAIN:
        desc |= 1 << 4;
        break;
    }
    configure(1, 128);
    set_args(VA(src), desc, 0);
    module_kernel(kernel, bytes, 20, 1, 128, 0);
    verify_tile(128, k, format);
}

/* Each selector picks a different nonzero in every adjacent pair.
 * In TMEM two rows eight apart share one metadata word. */
static unsigned tf32_position(unsigned row, unsigned k, unsigned selector) {
    return 2 * k + ((row + row / 8 + k + k / 4 + selector) & 1);
}

static void sparse_tf32(unsigned bytes) {
    for (unsigned i = 0; i < 128; ++i) {
        for (unsigned k = 0; k < 8; ++k) {
            buf->src[(k / 4 * 128 + i) * 4 + k % 4] = quarters(4 * left(i, k));
        }
        for (unsigned selector = 0; selector < 2; ++selector) {
            uint32_t bits = 0;
            for (unsigned j = 0; j < 8; ++j) {
                unsigned row = (i & ~8u) + j / 4 * 8;
                unsigned k = (i & 8) / 2 + j % 4;
                unsigned pos = tf32_position(row, k, selector);
                bits |= (pos & 1 ? 14u : 4u) << (4 * j);
            }
            buf->src[1280 + 2 * i + selector] = bits;
        }
    }
    for (unsigned j = 0; j < 8; ++j) {
        for (unsigned k = 0; k < 16; ++k) {
            buf->src[1024 + (k / 4 * 8 + j) * 4 + k % 4] = quarters(4 * right(k, j));
        }
    }
    for (unsigned selector = 0; selector < 2; ++selector) {
        unsigned desc = (8 << 24) | (1 << 17) | (2 << 10) | (2 << 7) | 0x14 | selector;
        configure(1, 128);
        set_args(VA(src), desc, 0);
        module_kernel("sparse_tf32", bytes, 20, 1, 128, 0);
        for (unsigned i = 0; i < 128; ++i) {
            for (unsigned j = 0; j < 8; ++j) {
                int sum = 0;
                for (unsigned k = 0; k < 8; ++k) {
                    sum += left(i, k) * right(tf32_position(i, k, selector), j);
                }
                CHECK(buf->result[8 * i + j] == quarters(4 * sum));
            }
        }
    }
}

static void test_module(unsigned bytes) {
    static const unsigned lengths[] = {0, 1, 31, 32, 33, 127, 128, 129, 1003};
    module_kernel("vecadd", 63, 28, 1, 64, AEMU_ACCEL_BAD_COMMAND);
    /* Reject a different architecture and a truncated section table. */
    uint8_t arch = buf->image[49];
    buf->image[49] = 90;
    module_kernel("vecadd", bytes, 28, 1, 64, AEMU_ACCEL_BAD_COMMAND);
    buf->image[49] = arch;
    module_kernel("vecadd", 64, 28, 1, 64, AEMU_ACCEL_BAD_COMMAND);
    module_kernel("absent", bytes, 28, 1, 64, AEMU_ACCEL_BAD_COMMAND);
    module_kernel("vecadd", bytes, 27, 1, 64, AEMU_ACCEL_BAD_COMMAND);
    module_kernel("reduce", bytes, 16, 1, 32, AEMU_ACCEL_BAD_COMMAND);
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(*lengths); i++) {
        unsigned n = lengths[i], groups = n ? (n + 47) / 48 : 1;
        configure(groups, 48);
        vectors(n, 1, false);
        set_args(VA(src), VA(other), n);
        module_kernel("vecadd", bytes, 28, groups, 48, 0);
        vectors(n, 1, true);
        module_kernel("saxpy", bytes, 28, groups, 48, 0);
        vectors(n, 2, true);
    }
    print("AEMU_B200_VECTOR_OK\n");
    static const uint32_t biases[] = {7, 13, 23, 37};
    configure(1, 32);
    set_args(0, 0, 0);
    module_kernel("private_words", bytes, 8, 1, 32, 0);
    for (unsigned i = 0; i < 32; i++) {
        CHECK(buf->result[i] == i + ((i & 4) ? 0 : biases[i & 3]));
    }
    for (unsigned i = 0; i < 8; i++) {
        buf->result[i] = 0;
    }
    module_kernel("histogram", bytes, 8, 5, 64, 0);
    for (unsigned i = 0; i < 8; i++) {
        CHECK(buf->result[i] == 40);
    }
    for (unsigned i = 0; i < 256; i++) {
        buf->src[i] = i + 1;
    }
    set_args(VA(src), 0, 0);
    module_kernel("reduce", bytes, 16, 4, 64, 0);
    for (unsigned i = 0; i < 4; i++) {
        CHECK(buf->result[i] == 2080 + i * 4096);
    }
    print("AEMU_B200_REDUCE_OK\n");
    set_args(VA(src), VA(other), 0);
    warp_tile();
    module_kernel("half_tile", bytes, 24, 1, 32, 0);
    verify_tile(16, 16, PLAIN);
    print("AEMU_B200_HMMA_OK\n");
    tensor_tile(bytes, PLAIN, 16, false, false);
    tensor_tile(bytes, PLAIN, 16, true, true);
    print("AEMU_B200_F16_BF16_OK\n");
    sparse_tf32(bytes);
    print("AEMU_B200_SPARSE_TF32_OK\n");
    tensor_tile(bytes, PLAIN, 8, false, false);
    tensor_tile(bytes, PLAIN, 8, true, true);
    tensor_tile(bytes, PLAIN, 8, false, true);
    tensor_tile(bytes, PLAIN, 8, true, false);
    print("AEMU_B200_FP8_OK\n");
    tensor_tile(bytes, INTEGER, 8, true, true);
    tensor_tile(bytes, MXFP8, 8, false, true);
    tensor_tile(bytes, MXFP4, 4, false, false);
    print("AEMU_B200_I8_MX_OK\n");
    tensor_tile(bytes, NVFP4, 4, false, false);
    print("AEMU_B200_FP4_OK\n");
}
#endif
