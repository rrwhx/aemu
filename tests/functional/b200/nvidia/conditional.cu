/* Device-controlled CUDA Graph branches, loops and executable updates. */
#include "check.cuh"

__global__ void choose(cudaGraphConditionalHandle cond, unsigned value) {
    cudaGraphSetConditional(cond, value);
}

__global__ void body(cudaGraphConditionalHandle cond, unsigned* value, unsigned step, unsigned limit) {
    *value += step;
    if (limit) {
        cudaGraphSetConditional(cond, *value < limit);
    }
}

static cudaKernelNodeParams kernel(void* fn, void** args) {
    cudaKernelNodeParams p{};
    p.func = fn;
    p.gridDim = p.blockDim = dim3(1);
    p.kernelParams = args;
    return p;
}

static bool test(cudaGraphConditionalNodeType kind, unsigned* value) {
    cudaGraph_t graph;
    cudaGraphConditionalHandle cond;
    CUDA_CHECK(cudaGraphCreate(&graph, 0));
    CUDA_CHECK(cudaGraphConditionalHandleCreate(&cond, graph, 0, cudaGraphCondAssignDefault));
    unsigned selection = 0;
    void* args[] = {&cond, &selection};
    auto select = kernel((void*)choose, args);
    cudaGraphNode_t start, branch;
    CUDA_CHECK(cudaGraphAddKernelNode(&start, graph, nullptr, 0, &select));
    cudaGraphNodeParams node{};
    node.type = cudaGraphNodeTypeConditional;
    node.conditional.handle = cond;
    node.conditional.type = kind;
    node.conditional.size = kind == cudaGraphCondTypeWhile ? 1 : kind == cudaGraphCondTypeIf ? 2
                                                                                             : 3;
    CUDA_CHECK(cudaGraphAddNode(&branch, graph, &start, 1, &node));
    for (unsigned i = 0; i < node.conditional.size; ++i) {
        unsigned step = i + 1, limit = kind == cudaGraphCondTypeWhile ? 5 : 0;
        void* params[] = {&cond, &value, &step, &limit};
        auto action = kernel((void*)body, params);
        cudaGraphNode_t child;
        CUDA_CHECK(cudaGraphAddKernelNode(&child, node.conditional.phGraph_out[i], nullptr, 0, &action));
    }
    cudaGraphExec_t exec;
    CUDA_CHECK(cudaGraphInstantiate(&exec, graph, 0));
    for (selection = 0; selection < 4; ++selection) {
        CUDA_CHECK(cudaGraphExecKernelNodeSetParams(exec, start, &select));
        CUDA_CHECK(cudaMemset(value, 0, sizeof(*value)));
        CUDA_CHECK(cudaGraphLaunch(exec, nullptr));
        unsigned actual;
        CUDA_CHECK(cudaMemcpy(&actual, value, sizeof(actual), cudaMemcpyDeviceToHost));
        unsigned expected = kind == cudaGraphCondTypeIf ? (selection ? 1 : 2) : kind == cudaGraphCondTypeWhile ? (selection ? 5 : 0)
                                                                            : selection < 3                    ? selection + 1
                                                                                                               : 0;
        if (actual != expected) {
            std::fprintf(stderr, "Conditional %d input=%u got=%u expected=%u\n",
                         int(kind), selection, actual, expected);
            return false;
        }
    }
    CUDA_CHECK(cudaGraphExecDestroy(exec));
    CUDA_CHECK(cudaGraphDestroy(graph));
    std::printf("Conditional type=%d passed\n", int(kind));
    return true;
}

int main() {
    unsigned* value;
    CUDA_CHECK(cudaMalloc(&value, sizeof(*value)));
    bool ok = test(cudaGraphCondTypeIf, value) && test(cudaGraphCondTypeWhile, value) &&
              test(cudaGraphCondTypeSwitch, value);
    CUDA_CHECK(cudaFree(value));
    return ok ? 0 : 1;
}
