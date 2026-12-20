/* Explicit FP16 convolution with a dynamic batch and spatial dimensions. */
#include "tensorRTCheck.h"
#include "convCheck.h"
#include <cuda_fp16.h>

using namespace nvinfer1;

int main(int argc, char** argv) {
    trt::Session session(argc, argv, true);
    constexpr int channels = 8, k = 3;
    std::vector<__half> weights(channels * channels * k * k);
    for (size_t i = 0; i < weights.size(); ++i) {
        weights[i] = __float2half(float(int((i * 17 + i / 5) % 7) - 3) / 8);
    }
    Dims4 small{1, channels, 5, 7}, normal{2, channels, 9, 9}, large{3, channels, 13, 15};
    if (session.needs_build()) {
        auto& net = *session.net;
        auto* x = net.addInput("x", DataType::kFLOAT, Dims4{-1, channels, -1, -1});
        trt::require(x, "convolution input");
        auto* narrow = net.addCast(*x, DataType::kHALF);
        trt::require(narrow, "cast to half");
        auto* conv = net.addConvolutionNd(*narrow->getOutput(0), channels, DimsHW{k, k},
                                          {DataType::kHALF, weights.data(), int64_t(weights.size())}, {DataType::kHALF, nullptr, 0});
        trt::require(conv, "convolution");
        auto* wide = net.addCast(*conv->getOutput(0), DataType::kFLOAT);
        trt::require(wide, "cast to float");
        wide->getOutput(0)->setName("y");
        net.markOutput(*wide->getOutput(0));

        auto* profile = session.builder->createOptimizationProfile();
        trt::require(profile &&
                         profile->setDimensions("x", OptProfileSelector::kMIN, small) &&
                         profile->setDimensions("x", OptProfileSelector::kOPT, normal) &&
                         profile->setDimensions("x", OptProfileSelector::kMAX, large) &&
                         session.config->addOptimizationProfile(profile) == 0,
                     "optimization profile");
        session.build();
    }
    Comparison diff{0};
    for (auto shape : {small, large, normal, small}) {
        int batch = shape.d[0], h = shape.d[2], w = shape.d[3];
        ImageShape in{channels, h, w}, out{channels, h - k + 1, w - k + 1};
        DeviceArray<float> input(batch * in.size()), output(batch * out.size());
        input.fill(91 + diff.count);
        session.run(input, output, &shape);
        // Products are multiples of 1/128. Round once to FP16 at the output.
        for (int n = 0; n < batch; n++) {
            auto ref = reference_conv(in, input.host.data() + n * in.size(), weights, out, k, 1, 0);
            for (int j = 0; j < out.size(); j++) {
                diff.check(output.host[n * out.size() + j], __half2float(__float2half(ref[j])));
            }
        }
        std::printf("TRT convolution batch=%d h=%d w=%d passed\n", batch, h, w);
    }
    std::printf("TRT dynamic convolution passed elements=%d\n", diff.count);
}
