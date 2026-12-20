/* NVFP4 projection with per-block E4M3 scales and runtime quantization. */
#include "tensorRTCheck.h"
#include <cuda_fp16.h>

using namespace nvinfer1;

constexpr int rows = 64, cols = 128, depth = 128, block = 16;
constexpr float magnitudes[] = {0, .5f, 1, 1.5f, 2, 3, 4, 6};

static float value(unsigned code) {
    return magnitudes[code & 7] * (code & 8 ? -1 : 1);
}

static void build(trt::Session& session, const uint8_t* weights, const uint8_t* scales) {
    auto& net = *session.net;
    auto* x = net.addInput("x", DataType::kFLOAT, Dims2{rows, depth});
    __half one = __float2half(1);
    auto* scale = net.addConstant(Dims{}, {DataType::kHALF, &one, 1});
    auto* w = net.addConstant(Dims2{cols, depth}, {DataType::kFP4, weights, cols * depth});
    auto* s = net.addConstant(Dims2{cols, depth / block}, {DataType::kFP8, scales, cols * depth / block});
    trt::require(x && scale && w && s, "NVFP4 inputs");
    auto* half = net.addCast(*x, DataType::kHALF);
    trt::require(half, "FP16 activation");
    // TensorRT 10.16 requires the scalar block-size API when a second
    // scale quantizes the per-block scales. The 2D overload is rejected.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    auto* q = net.addDynamicQuantize(*half->getOutput(0), 1, block,
                                     DataType::kFP4, DataType::kFP8);
#pragma GCC diagnostic pop
    trt::require(q, "dynamic NVFP4 quantization");
    q->setInput(1, *scale->getOutput(0));
    auto expand = [&](ITensor* data, ITensor* factors) {
        auto* factor = net.addDequantize(*factors, *scale->getOutput(0), DataType::kHALF);
        trt::require(factor, "FP8 block scale");
        auto* dq = net.addDequantize(*data, *factor->getOutput(0), DataType::kHALF);
        trt::require(dq, "FP4 data");
        return dq->getOutput(0);
    };
    auto* a = expand(q->getOutput(0), q->getOutput(1));
    auto* b = expand(w->getOutput(0), s->getOutput(0));
    auto* product = net.addMatrixMultiply(*a, MatrixOperation::kNONE, *b, MatrixOperation::kTRANSPOSE);
    trt::require(product, "NVFP4 product");
    auto* out = net.addCast(*product->getOutput(0), DataType::kFLOAT);
    trt::require(out, "FP32 output");
    out->getOutput(0)->setName("y");
    net.markOutput(*out->getOutput(0));
    session.build();
}

int main(int argc, char** argv) {
    trt::Session session(argc, argv, true);
    std::vector<uint8_t> weights(cols * depth / 2), scales(cols * depth / block);
    std::vector<float> decoded(cols * depth);
    for (int i = 0; i < cols * depth; ++i) {
        unsigned code = (i * 13 + i / 17 + i / depth) & 15;
        unsigned shift = (i / block + i / depth) % 3;
        weights[i / 2] |= code << (4 * (i % 2));
        scales[i / block] = (7 - shift) << 3;
        decoded[i] = value(code) / (1 << shift);
    }
    if (session.needs_build()) {
        build(session, weights.data(), scales.data());
    }
    DeviceArray<float> input(rows * depth), output(rows * cols);
    // Every block contains a magnitude of six before scaling, so its
    // computed scale is exact. Adjacent blocks use different scales.
    for (int i = 0; i < rows * depth; ++i) {
        unsigned code = (i * 7 + i / block) & 15;
        input.host[i] = value(code) / (1 << ((i / block) % 3));
    }
    input.upload();
    session.run(input, output);
    Comparison diff{0};
    for (int i = 0; i < rows; ++i) {
        for (int j = 0; j < cols; ++j) {
            float sum = 0;
            for (int k = 0; k < depth; ++k) {
                sum += input.host[i * depth + k] * decoded[j * depth + k];
            }
            diff.check(output.host[i * cols + j], __half2float(__float2half(sum)));
        }
    }
    std::printf("TRT NVFP4 passed outputs=%d\n", diff.count);
}
