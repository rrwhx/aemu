/* CPU references for the optional b5046 numerical probe. */
/* b5046 switches from MMVQ to MMQ above eight columns. The latter
 * reduces groups of four floats per lane and uses FP32 scale records
 * for symmetric weights. Preserve the intermediate FP32 reciprocals. */
typedef struct Block {
    float scale, correction;
    int8_t q[32];
} Block;

static float half_round(float v) {
    return ggml_fp16_to_fp32(ggml_fp32_to_fp16(v));
}

/* The b5046 CPU path uses a half-precision lookup table. Its CUDA
 * kernel evaluates the tanh approximation directly in FP32. */
static bool check_gelu(Probe* p, const struct ggml_tensor* t, const float* actual) {
    if (!p->replay || t->op != GGML_OP_UNARY || ggml_get_unary_op(t) != GGML_UNARY_OP_GELU) {
        return false;
    }
    const struct ggml_tensor* src = t->src[0];
    require(src->type == GGML_TYPE_F32 && ggml_is_contiguous(src) &&
                ggml_are_same_shape(src, t) && ggml_backend_buffer_is_host(src->buffer),
            "GELU input");
    const float* input = src->data;
    if (src->data == t->data) {
        require(src == p->previous, "in-place GELU input");
        input = p->previous_data;
    }
    double maximum = 0;
    size_t bad = 0;
    for (int64_t i = 0; i < ggml_nelements(src); i++) {
        double x = input[i];
        double v = 0.5 * x * (1 + tanh(sqrt(2 / M_PI) * x * (1 + 0.044715 * x * x)));
        maximum = fmax(maximum, fabs(v - actual[i]));
        bad += mismatch(v, actual[i]);
    }
    printf("gelu %s max_abs=%.8g mismatches=%zu\n", t->name, maximum, bad);
    p->mismatches += bad;
    return true;
}

static float activation_sum(const float* src, bool mmq) {
    float tmp[32];
    memcpy(tmp, src, sizeof(tmp));
    if (mmq) {
        for (unsigned i = 0; i < 8; i++) {
            tmp[i] = src[4 * i] + src[4 * i + 1] + src[4 * i + 2] + src[4 * i + 3];
        }
    }
    for (int step = mmq ? 4 : 16; step; step /= 2) {
        for (int i = 0; i < step; i++) {
            tmp[i] += tmp[i + step];
        }
    }
    return tmp[0];
}

#ifdef PROBE_CUDA_SUMS
#include "ggml-quants.h"

/* CPU-only control experiment for b5046 MMVQ. Keep ggml's integer
 * quantization and scales and replace only its Q8_1 block sums. */
void __real_quantize_row_q8_1(const float* x, void* dst, int64_t n);

void __wrap_quantize_row_q8_1(const float* x, void* dst, int64_t n) {
    _Static_assert(QK8_1 == 32, "Q8_1 block width");
    __real_quantize_row_q8_1(x, dst, n);
    block_q8_1* blocks = dst;
    for (int64_t i = 0; i < n / QK8_1; i++) {
        blocks[i].s = ggml_fp32_to_fp16(activation_sum(x + i * QK8_1, false));
    }
}
#endif

static void quantize(Block* block, const float* src, bool mmq, bool sum) {
    float peak = 0;
    for (unsigned i = 0; i < 32; i++) {
        require(isfinite(src[i]), "activation");
        peak = fmaxf(peak, fabsf(src[i]));
    }
    float scale = peak * (1.0f / 127);
    float inverse = peak ? (mmq ? (1.0f / peak) * 127 : 1.0f / scale) : 0;
    if (mmq && peak) {
        scale = 1.0f / inverse;
    }
    block->scale = mmq && !sum ? scale : half_round(scale);
    int total = 0;
    for (unsigned i = 0; i < 32; i++) {
        block->q[i] = roundf(src[i] * inverse);
        total += block->q[i];
    }
    block->correction = half_round(activation_sum(src, mmq)) - block->scale * total;
}

/* ggml dequantizes each weight including its offset. A kernel that
 * multiplies the offset by the stored activation sum needs the difference
 * between that sum and the sum of the quantized activations. */
static float prepare_group(enum ggml_type type, const uint8_t* w, unsigned group, bool mmq,
                           float* values) {
    ggml_fp16_t scale;
    memcpy(&scale, w, sizeof(scale));
    switch (type) {
    case GGML_TYPE_Q4_0:
        return mmq ? 0 : -8 * ggml_fp16_to_fp32(scale);
    case GGML_TYPE_Q5_0:
        return mmq ? 0 : -16 * ggml_fp16_to_fp32(scale);
    case GGML_TYPE_Q4_1:
    case GGML_TYPE_Q5_1:
        memcpy(&scale, w + 2, sizeof(scale));
        return ggml_fp16_to_fp32(scale);
    case GGML_TYPE_Q4_K:
    case GGML_TYPE_Q5_K: {
        if (!mmq) {
            return 0;
        }
        /* load_tiles_q{4,5}_K stores a pair of FP16 coefficients per
         * 32 weights before the MMA. CPU dequantization keeps them in FP32. */
        const uint8_t* q = w + 4;
        unsigned sc = group < 4 ? q[group] & 63 : (q[group + 4] & 15) | ((q[group - 4] >> 6) << 4);
        unsigned mn = group < 4 ? q[group + 4] & 63 : (q[group + 4] >> 4) | ((q[group] >> 6) << 4);
        float d = half_round(ggml_fp16_to_fp32(scale) * sc);
        memcpy(&scale, w + 2, sizeof(scale));
        float offset = half_round(-ggml_fp16_to_fp32(scale) * mn);
        bool q5 = type == GGML_TYPE_Q5_K;
        const uint8_t* high = w + 16;
        const uint8_t* low = high + (q5 ? 32 : 0) + 32 * (group / 2);
        for (int j = 0; j < 32; j++) {
            int v = (low[j] >> (4 * (group & 1))) & 15;
            if (q5) {
                v |= ((high[j] >> group) & 1) << 4;
            }
            values[j] = d * v + offset;
        }
        return offset;
    }
    default:
        return 0;
    }
}

static bool supported(enum ggml_type type) {
    switch (type) {
    case GGML_TYPE_Q4_0:
    case GGML_TYPE_Q4_1:
    case GGML_TYPE_Q5_0:
    case GGML_TYPE_Q5_1:
    case GGML_TYPE_Q8_0:
    case GGML_TYPE_Q3_K:
    case GGML_TYPE_Q4_K:
    case GGML_TYPE_Q5_K:
    case GGML_TYPE_Q6_K:
    case GGML_TYPE_IQ4_NL:
    case GGML_TYPE_IQ4_XS:
        return true;
    default:
        return false;
    }
}

/* Hold the hidden vector fixed while changing the final projection.
 * This diagnostic never writes into the model or picks a continuation. */
static void compare_projection(const struct ggml_tensor* weight, const float* input,
                               const float* mmvq) {
    int width = weight->ne[0], rows = weight->ne[1];
    const struct ggml_type_traits_cpu* cpu = ggml_get_type_traits_cpu(weight->type);
    const struct ggml_type_traits_cpu* vec = ggml_get_type_traits_cpu(cpu->vec_dot_type);
    void* packed = malloc(ggml_row_size(cpu->vec_dot_type, width));
    float* scores = malloc(rows * sizeof(*scores));
    require(packed && scores && vec->from_float && cpu->vec_dot, "CPU projection");
    vec->from_float(input, packed, width);
    for (int i = 0; i < rows; i++) {
        const uint8_t* row = (const uint8_t*)weight->data + i * weight->nb[1];
        cpu->vec_dot(width, &scores[i], 0, row, 0, packed, 0, 1);
        require(isfinite(scores[i]), "CPU projection logit");
    }
    top("projection input=CUDA dot=ggml", scores, rows);
    top("projection input=CUDA dot=mmvq_reference", mmvq, rows);
    free(scores);
    free(packed);
}

static void check_product(Probe* p, const struct ggml_tensor* weight,
                          const float* input, const float* output, int columns) {
    enum ggml_type type = weight->type;
    const struct ggml_type_traits* traits = ggml_get_type_traits(type);
    require(ggml_backend_buffer_is_host(weight->buffer) && traits->to_float &&
                ggml_is_contiguous(weight) && weight->ne[0] % 32 == 0,
            "matrix layout");
    bool mmq = columns > 8;
    bool sum = type == GGML_TYPE_Q4_0 || type == GGML_TYPE_Q4_1 || type == GGML_TYPE_Q5_1 ||
               type == GGML_TYPE_Q4_K || type == GGML_TYPE_Q5_K;
    size_t groups = traits->blck_size / 32;
    size_t count = weight->ne[0] / 32;
    Block* blocks = calloc(count * columns, sizeof(*blocks));
    float* values = malloc(weight->ne[0] * sizeof(*values));
    float* offsets = calloc(count, sizeof(*offsets));
    bool projection = !p->replay && columns == 1 && type == GGML_TYPE_Q6_K &&
                      !strcmp(weight->name, "output.weight");
    float* scores = projection ? malloc(weight->ne[1] * sizeof(*scores)) : NULL;
    require(blocks && values && offsets && (!projection || scores), "quantization");
    for (size_t i = 0; i < count * columns; i++) {
        quantize(&blocks[i], input + i * 32, mmq, sum);
    }
    double max_error = 0;
    size_t worst = 0;
    unsigned bad = 0;
    for (size_t row = 0; row < weight->ne[1]; row++) {
        const uint8_t* w = (const uint8_t*)weight->data + row * weight->nb[1];
        traits->to_float(w, values, weight->ne[0]);
        for (size_t i = 0; i < count; i++) {
            const uint8_t* data = w + (i / groups) * weight->nb[0];
            offsets[i] = prepare_group(type, data, i % groups, mmq, values + 32 * i);
        }
        for (int col = 0; col < columns; col++) {
            double expected = 0;
            for (size_t i = 0; i < count; i++) {
                const Block* b = &blocks[col * count + i];
                double dot = 0;
                for (int j = 0; j < 32; j++) {
                    dot += (double)values[32 * i + j] * b->q[j];
                }
                expected += dot * b->scale + (double)offsets[i] * b->correction;
            }
            size_t index = col * weight->ne[1] + row;
            if (scores) {
                scores[row] = expected;
            }
            double error = fabs(output[index] - expected);
            if (error > max_error) {
                worst = index;
                max_error = error;
            }
            bad += mismatch(expected, output[index]);
        }
    }
    printf("%s %s format=%s columns=%d rows=%lld max_abs=%.8g index=%zu mismatches=%u\n",
           mmq ? "mmq" : "mmvq", weight->name, ggml_type_name(type), columns,
           (long long)weight->ne[1], max_error, worst, bad);
    p->mismatches += bad;
    free(values);
    free(offsets);
    free(blocks);
    if (scores) {
        compare_projection(weight, input, scores);
        free(scores);
    }
}

/* Dense GEMMs used by b5046 without Flash Attention. The K projection
 * requests FP32 accumulation. The V projection can round to half after
 * each MMA, while a single vector uses half2 products. */
static float tf32_round(float v) {
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    bits = (bits + 0x1000) & ~0x1fffu;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static float element(const struct ggml_tensor* t, int i, int j, int k) {
    const char* data = (const char*)t->data + i * t->nb[0] + j * t->nb[1] + k * t->nb[2];
    if (t->type == GGML_TYPE_F16) {
        ggml_fp16_t h;
        memcpy(&h, data, sizeof(h));
        return ggml_fp16_to_fp32(h);
    }
    float v;
    memcpy(&v, data, sizeof(v));
    return v;
}

static bool dense_product(Probe* p, const struct ggml_tensor* t, const float* actual) {
    const struct ggml_tensor *a = t->src[0], *b = t->src[1];
    if (!p->replay || t->op != GGML_OP_MUL_MAT ||
        (a->type != GGML_TYPE_F16 && a->type != GGML_TYPE_F32) ||
        b->type != GGML_TYPE_F32 || t->ne[3] != 1) {
        return false;
    }
    require(ggml_backend_buffer_is_host(a->buffer) && ggml_backend_buffer_is_host(b->buffer),
            "CPU matrix operands");
    bool vector = b->ne[1] == 1;
    bool half = a->type == GGML_TYPE_F16;
    bool low = half && t->op_params[0] == GGML_PREC_DEFAULT;
    unsigned errors = 0;
    double maximum = 0;
    for (int z = 0; z < t->ne[2]; z++) {
        int head = z / (b->ne[2] / a->ne[2]);
        for (int j = 0; j < t->ne[1]; j++) {
            for (int i = 0; i < t->ne[0]; i++) {
                float sum = 0;
                for (int k = 0; k < a->ne[0]; k++) {
                    float x = element(a, k, i, head), y = element(b, k, j, z);
                    if (half && (!vector || low)) {
                        y = half_round(y);
                    } else if (!half && !vector) {
                        x = tf32_round(x);
                        y = tf32_round(y);
                    }
                    sum += low && vector ? half_round(x * y) : x * y;
                    if (low && !vector && k % 16 == 15) {
                        sum = half_round(sum);
                    }
                }
                size_t idx = (z * t->ne[1] + j) * t->ne[0] + i;
                maximum = fmax(maximum, fabs(sum - actual[idx]));
                errors += mismatch(sum, actual[idx]);
            }
        }
    }
    printf("dense %s vector=%d half=%d low=%d max_abs=%.8g mismatches=%u\n",
           t->name, vector, half, low, maximum, errors);
    p->mismatches += errors;
    return true;
}
