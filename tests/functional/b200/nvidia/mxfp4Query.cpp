/* Run one Stories42M query projection through the guest CUDA driver. */
#include "computeCheck.cuh"
#include <fstream>

extern "C" int mxfp4_gemm(int m, int n, int k, const uint8_t* a, const uint8_t* b, float* out);

int main() {
    constexpr int tokens = 128, width = 512, stride = width / 32 * 17;
    static uint8_t activations[tokens * stride], weights[width * stride];
    static float expected[tokens * width], actual[tokens * width];
    std::ifstream file("mxfp4Query.bin", std::ios::binary);
    auto read = [&](auto& data) {
        return bool(file.read(reinterpret_cast<char*>(data), sizeof(data)));
    };
    if (!read(activations) || !read(weights) || !read(expected) || file.peek() != EOF) {
        std::fprintf(stderr, "Missing or invalid mxfp4Query.bin\n");
        return 1;
    }
    int rc = mxfp4_gemm(tokens, width, width, activations, weights, actual);
    if (rc) {
        std::fprintf(stderr, "mxfp4_gemm failed (%d)\n", rc);
        return 1;
    }
    Comparison diff{0};
    for (int i = 0; i < tokens * width; i++) {
        diff.check(actual[i], expected[i]);
    }
    std::printf("MXFP4 query passed tokens=%d outputs=%d\n", tokens, diff.count);
    return 0;
}
