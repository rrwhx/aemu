#include <ttnn/device.hpp>
#include <ttnn/types.hpp>
#include <ttnn/operations/eltwise/binary/binary.hpp>
#include <ttnn/operations/matmul/matmul.hpp>

#include <cstdio>
#include <vector>

int main() {
    using namespace ttnn;
    using tt::tt_metal::PageConfig;
    using tt::tt_metal::TensorLayout;
    using tt::tt_metal::TensorSpec;

    // Every partial dot product is an integer of magnitude at most 3 * 64.
    constexpr unsigned n = 64;
    std::vector<bfloat16> a(n * n), b(n * n);
    for (unsigned i = 0; i < n * n; ++i) {
        a[i] = int((i * 113 % 257) % 5) - 2;
        b[i] = int((i * 37 % 101) % 3) - 1;
    }

    auto device = open_mesh_device(0);
    TensorLayout layout(DataType::BFLOAT16, PageConfig(TILE_LAYOUT), DRAM_MEMORY_CONFIG);
    TensorSpec spec(Shape({n, n}), layout);
    auto x = Tensor::from_vector(a, spec, device.get()) + 1.0f;
    auto w = Tensor::from_vector(b, spec, device.get());
    auto y = matmul(x, w);
    auto sum = x.to_vector<bfloat16>();
    auto product = y.to_vector<bfloat16>();
    if (sum.size() != n * n || product.size() != n * n) {
        return 1;
    }
    for (unsigned i = 0; i < n * n; ++i) {
        float expected = 0;
        for (unsigned k = 0; k < n; ++k) {
            expected += (float(a[i / n * n + k]) + 1) * float(b[k * n + i % n]);
        }
        if (float(sum[i]) != float(a[i]) + 1 || float(product[i]) != expected) {
            std::fprintf(stderr, "index %u add %g expected %g matmul %g expected %g\n", i,
                         float(sum[i]), float(a[i]) + 1, float(product[i]), expected);
            return 1;
        }
    }
    std::puts("TT-NN add and matmul matched 4096 BF16 elements each");
}
