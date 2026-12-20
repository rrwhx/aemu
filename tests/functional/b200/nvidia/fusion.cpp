/* Exercise a real cuDNN backend graph. Only X, W, the residual and
 * Y have device addresses. The execution plan owns both virtual tensors. */
#include "dnnCheck.h"
#include <cuda_fp16.h>

using Desc = cudnnBackendDescriptor_t;
constexpr int64_t channels = 32, extent = 16;

struct Graph {
    std::vector<Desc> descriptors;

    Desc create(cudnnBackendDescriptorType_t type) {
        Desc desc;
        dnn(cudnnBackendCreateDescriptor(type, &desc));
        descriptors.push_back(desc);
        return desc;
    }
    ~Graph() {
        while (!descriptors.empty()) {
            dnn(cudnnBackendDestroyDescriptor(descriptors.back()));
            descriptors.pop_back();
        }
    }
    template <class T>
    static void set(Desc d, cudnnBackendAttributeName_t key, cudnnBackendAttributeType_t type,
                    T value) {
        dnn(cudnnBackendSetAttribute(d, key, type, 1, &value));
    }
    static void link(Desc d, cudnnBackendAttributeName_t key, Desc input) {
        set(d, key, CUDNN_TYPE_BACKEND_DESCRIPTOR, input);
    }
    Desc tensor(int64_t id, bool intermediate = false) {
        bool filter = id == 'w';
        int64_t size = filter ? 3 : extent;
        int64_t dims[] = {filter ? channels : 1, channels, size, size};
        int64_t strides[] = {channels * size * size, 1, channels * size, channels};
        Desc d = create(CUDNN_BACKEND_TENSOR_DESCRIPTOR);
        set(d, CUDNN_ATTR_TENSOR_DATA_TYPE, CUDNN_TYPE_DATA_TYPE,
            intermediate ? CUDNN_DATA_FLOAT : CUDNN_DATA_HALF);
        set(d, CUDNN_ATTR_TENSOR_UNIQUE_ID, CUDNN_TYPE_INT64, id);
        set(d, CUDNN_ATTR_TENSOR_BYTE_ALIGNMENT, CUDNN_TYPE_INT64, int64_t(16));
        set(d, CUDNN_ATTR_TENSOR_IS_VIRTUAL, CUDNN_TYPE_BOOLEAN, intermediate);
        dnn(cudnnBackendSetAttribute(d, CUDNN_ATTR_TENSOR_DIMENSIONS, CUDNN_TYPE_INT64, 4, dims));
        dnn(cudnnBackendSetAttribute(d, CUDNN_ATTR_TENSOR_STRIDES, CUDNN_TYPE_INT64, 4, strides));
        dnn(cudnnBackendFinalize(d));
        return d;
    }
    Desc conv(Desc x, Desc w, Desc y) {
        Desc d = create(CUDNN_BACKEND_CONVOLUTION_DESCRIPTOR);
        set(d, CUDNN_ATTR_CONVOLUTION_COMP_TYPE, CUDNN_TYPE_DATA_TYPE, CUDNN_DATA_FLOAT);
        set(d, CUDNN_ATTR_CONVOLUTION_CONV_MODE, CUDNN_TYPE_CONVOLUTION_MODE, CUDNN_CROSS_CORRELATION);
        set(d, CUDNN_ATTR_CONVOLUTION_SPATIAL_DIMS, CUDNN_TYPE_INT64, int64_t(2));
        int64_t pair[] = {1, 1};
        for (auto attr : {CUDNN_ATTR_CONVOLUTION_PRE_PADDINGS, CUDNN_ATTR_CONVOLUTION_POST_PADDINGS,
                          CUDNN_ATTR_CONVOLUTION_FILTER_STRIDES, CUDNN_ATTR_CONVOLUTION_DILATIONS}) {
            dnn(cudnnBackendSetAttribute(d, attr, CUDNN_TYPE_INT64, 2, pair));
        }
        dnn(cudnnBackendFinalize(d));
        Desc op = create(CUDNN_BACKEND_OPERATION_CONVOLUTION_FORWARD_DESCRIPTOR);
        link(op, CUDNN_ATTR_OPERATION_CONVOLUTION_FORWARD_CONV_DESC, d);
        link(op, CUDNN_ATTR_OPERATION_CONVOLUTION_FORWARD_X, x);
        link(op, CUDNN_ATTR_OPERATION_CONVOLUTION_FORWARD_W, w);
        link(op, CUDNN_ATTR_OPERATION_CONVOLUTION_FORWARD_Y, y);
        set(op, CUDNN_ATTR_OPERATION_CONVOLUTION_FORWARD_ALPHA, CUDNN_TYPE_FLOAT, one);
        set(op, CUDNN_ATTR_OPERATION_CONVOLUTION_FORWARD_BETA, CUDNN_TYPE_FLOAT, zero);
        dnn(cudnnBackendFinalize(op));
        return op;
    }
    Desc pointwise(cudnnPointwiseMode_t mode, Desc x, Desc y, Desc b = nullptr) {
        Desc d = create(CUDNN_BACKEND_POINTWISE_DESCRIPTOR);
        set(d, CUDNN_ATTR_POINTWISE_MODE, CUDNN_TYPE_POINTWISE_MODE, mode);
        set(d, CUDNN_ATTR_POINTWISE_MATH_PREC, CUDNN_TYPE_DATA_TYPE, CUDNN_DATA_FLOAT);
        dnn(cudnnBackendFinalize(d));
        Desc op = create(CUDNN_BACKEND_OPERATION_POINTWISE_DESCRIPTOR);
        link(op, CUDNN_ATTR_OPERATION_POINTWISE_PW_DESCRIPTOR, d);
        link(op, CUDNN_ATTR_OPERATION_POINTWISE_XDESC, x);
        link(op, CUDNN_ATTR_OPERATION_POINTWISE_YDESC, y);
        if (b) {
            link(op, CUDNN_ATTR_OPERATION_POINTWISE_BDESC, b);
        }
        dnn(cudnnBackendFinalize(op));
        return op;
    }
    Desc plan(cudnnHandle_t handle) {
        Desc a = tensor('a', true), b = tensor('b', true);
        Desc ops[] = {conv(tensor('x'), tensor('w'), a),
                      pointwise(CUDNN_POINTWISE_ADD, a, b, tensor('r')),
                      pointwise(CUDNN_POINTWISE_RELU_FWD, b, tensor('y'))};
        Desc graph = create(CUDNN_BACKEND_OPERATIONGRAPH_DESCRIPTOR);
        set(graph, CUDNN_ATTR_OPERATIONGRAPH_HANDLE, CUDNN_TYPE_HANDLE, handle);
        dnn(cudnnBackendSetAttribute(graph, CUDNN_ATTR_OPERATIONGRAPH_OPS,
                                     CUDNN_TYPE_BACKEND_DESCRIPTOR, 3, ops));
        dnn(cudnnBackendFinalize(graph));
        auto mode = CUDNN_HEUR_MODE_A;
        Desc heur = create(CUDNN_BACKEND_ENGINEHEUR_DESCRIPTOR);
        link(heur, CUDNN_ATTR_ENGINEHEUR_OPERATION_GRAPH, graph);
        set(heur, CUDNN_ATTR_ENGINEHEUR_MODE, CUDNN_TYPE_HEUR_MODE, mode);
        dnn(cudnnBackendFinalize(heur));
        int64_t count;
        dnn(cudnnBackendGetAttribute(heur, CUDNN_ATTR_ENGINEHEUR_RESULTS,
                                     CUDNN_TYPE_BACKEND_DESCRIPTOR, 0, &count, nullptr));
        std::printf("cuDNN heuristic A candidates=%lld\n", (long long)count);
        if (count <= 0) {
            std::fprintf(stderr, "No cuDNN candidates\n");
            std::exit(1);
        }
        std::vector<Desc> choices(count);
        for (auto& cfg : choices) {
            cfg = create(CUDNN_BACKEND_ENGINECFG_DESCRIPTOR);
        }
        dnn(cudnnBackendGetAttribute(heur, CUDNN_ATTR_ENGINEHEUR_RESULTS,
                                     CUDNN_TYPE_BACKEND_DESCRIPTOR, count, &count, choices.data()));
        for (int64_t i = 0; i < count; i++) {
            Desc plan = create(CUDNN_BACKEND_EXECUTION_PLAN_DESCRIPTOR);
            set(plan, CUDNN_ATTR_EXECUTION_PLAN_HANDLE, CUDNN_TYPE_HANDLE, handle);
            link(plan, CUDNN_ATTR_EXECUTION_PLAN_ENGINE_CONFIG, choices[i]);
            if (cudnnBackendFinalize(plan) == CUDNN_STATUS_SUCCESS) {
                return plan;
            }
        }
        std::fprintf(stderr, "No cuDNN execution plan\n");
        std::exit(1);
    }
};

static void run(cudnnHandle_t handle) {
    Graph g;
    Desc plan = g.plan(handle);
    int64_t count, bytes;
    dnn(cudnnBackendGetAttribute(plan, CUDNN_ATTR_EXECUTION_PLAN_WORKSPACE_SIZE,
                                 CUDNN_TYPE_INT64, 1, &count, &bytes));
    Image img(channels, extent, extent, CUDNN_DATA_HALF, CUDNN_TENSOR_NHWC);
    DeviceArray<__half> x(img.size()), w(channels * channels * 9), r(img.size()), y(img.size());
    x.fill(21);
    w.fill(33);
    r.fill(9);
    y.poison();
    DeviceArray<uint8_t> scratch(std::max<int64_t>(bytes, 1));
    int64_t ids[] = {'x', 'w', 'r', 'y'};
    void* ptrs[] = {x.ptr, w.ptr, r.ptr, y.ptr};
    Desc pack = g.create(CUDNN_BACKEND_VARIANT_PACK_DESCRIPTOR);
    dnn(cudnnBackendSetAttribute(pack, CUDNN_ATTR_VARIANT_PACK_UNIQUE_IDS, CUDNN_TYPE_INT64, 4, ids));
    dnn(cudnnBackendSetAttribute(pack, CUDNN_ATTR_VARIANT_PACK_DATA_POINTERS, CUDNN_TYPE_VOID_PTR, 4, ptrs));
    g.set(pack, CUDNN_ATTR_VARIANT_PACK_WORKSPACE, CUDNN_TYPE_VOID_PTR, scratch.ptr);
    dnn(cudnnBackendFinalize(pack));
    std::printf("cuDNN executing graph workspace=%lld\n", (long long)bytes);
    dnn(cudnnBackendExecute(handle, plan, pack));
    y.download();
    auto ref = reference_conv(img, x.host.data(), w.host, img, 3, 1, 1);
    Comparison diff{0};
    for (int i = 0; i < img.size(); ++i) {
        __half expected = std::max(0.f, ref[i] + float(r.host[i]));
        diff.check(float(y.host[i]), float(expected));
    }
    std::printf("cuDNN conv residual ReLU passed elements=%d\n", diff.count);
}

int main() {
    std::setbuf(stdout, nullptr);
    cudnnHandle_t handle;
    dnn(cudnnCreate(&handle));
    run(handle);
    dnn(cudnnDestroy(handle));
}
