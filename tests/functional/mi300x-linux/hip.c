/* Run the same linked gfx942 kernel through the distribution HIP module API. */
#include <hip/hip_runtime_api.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gemm.h"

#define HIP(expr)                                                            \
    do {                                                                     \
        hipError_t rc = (expr);                                              \
        if (rc != hipSuccess) {                                              \
            printf("%s failed (%d) %s\n", #expr, rc, hipGetErrorString(rc)); \
            return 1;                                                        \
        }                                                                    \
    } while (0)

int main(void) {
    hipDeviceProp_t prop;
    hipModule_t module;
    hipFunction_t function;
    int version;
    unsigned k = GEMM_K;
    float a[GEMM_ROWS * GEMM_K], b[GEMM_K * GEMM_COLS];
    float out[GEMM_ROWS * GEMM_COLS];

    setvbuf(stdout, NULL, _IONBF, 0);
    HIP(hipInit(0));
    HIP(hipRuntimeGetVersion(&version));
    HIP(hipSetDevice(0));
    HIP(hipGetDeviceProperties(&prop, 0));
    printf("HIP runtime=%d GPU=%s arch=%s\n", version, prop.name, prop.gcnArchName);
    if (strncmp(prop.gcnArchName, "gfx942", 6)) {
        return 1;
    }
    HIP(hipModuleLoad(&module, "/gemm.hsaco"));
    HIP(hipModuleGetFunction(&function, module, "gemm"));

    gemm_inputs(a, b);
    for (unsigned i = 0; i < GEMM_ROWS * GEMM_COLS; i++) {
        out[i] = -1024;
    }
    void* buffer;
    HIP(hipMalloc(&buffer, sizeof(a) + sizeof(b) + sizeof(out)));
    float* device_a = buffer;
    float* device_b = device_a + GEMM_ROWS * GEMM_K;
    float* device_out = device_b + GEMM_K * GEMM_COLS;
    HIP(hipMemcpy(device_a, a, sizeof(a), hipMemcpyHostToDevice));
    HIP(hipMemcpy(device_b, b, sizeof(b), hipMemcpyHostToDevice));
    HIP(hipMemcpy(device_out, out, sizeof(out), hipMemcpyHostToDevice));

    void* args[] = {&device_out, &device_a, &device_b, &k};
    HIP(hipModuleLaunchKernel(function, GEMM_ROWS, 1, 1, GEMM_COLS, 1, 1,
                              0, NULL, args, NULL));
    HIP(hipDeviceSynchronize());
    HIP(hipMemcpy(out, device_out, sizeof(out), hipMemcpyDeviceToHost));
    HIP(hipFree(buffer));
    HIP(hipModuleUnload(module));
    if (!gemm_check(out)) {
        puts("HIP GEMM result mismatch");
        return 1;
    }
    printf("HIP GEMM verified %u outputs\n", GEMM_ROWS * GEMM_COLS);
    return 0;
}
