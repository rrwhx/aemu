/* Optional llama.cpp b6500 evaluation callback. Capture the input and
 * result of each selected operation before the graph reuses its storage. */
#pragma once

#include <ggml-backend.h>
#include <cinttypes>
#include <cstring>
#include <sys/mount.h>
#include <sys/stat.h>

class PrefillTrace {
    FILE* file = nullptr;
    std::vector<char> data;

    void tensor(const char* field, const ggml_tensor* t) {
        size_t size = ggml_nbytes(t);
        data.resize(size);
        ggml_backend_tensor_get(t, data.data(), 0, size);
        std::fprintf(file, "%s %s", field, ggml_type_name(t->type));
        for (int64_t n : t->ne) {
            std::fprintf(file, " %" PRId64, n);
        }
        for (size_t stride : t->nb) {
            std::fprintf(file, " %zu", stride);
        }
        std::fprintf(file, " %zu\n", size);
        check(std::fwrite(data.data(), 1, size, file) == size, "write prefill tensor");
    }

    static bool evaluate(ggml_tensor* t, bool ask, void* opaque) {
        auto& trace = *static_cast<PrefillTrace*>(opaque);
        if (!trace.file) {
            return false;
        }
        if (ask) {
            return t->op == GGML_OP_FLASH_ATTN_EXT || t->op == GGML_OP_SET_ROWS ||
                   (t->op == GGML_OP_MUL_MAT && ggml_is_quantized(t->src[0]->type));
        }
        switch (t->op) {
        case GGML_OP_MUL_MAT:
            std::fprintf(trace.file, "projection %s\n", t->src[0]->name);
            trace.tensor("input", t->src[1]);
            trace.tensor("output", t);
            break;
        case GGML_OP_SET_ROWS:
            trace.tensor("rows", t->src[0]);
            trace.tensor("indices", t->src[1]);
            break;
        case GGML_OP_FLASH_ATTN_EXT: {
            float scale;
            std::memcpy(&scale, t->op_params, sizeof(scale));
            check(t->src[3] && !t->src[4], "masked attention without sinks");
            // A CUDA graph can schedule an unsupported head size on CPU.
            const char* backend = ggml_backend_buffer_is_host(t->buffer) ? "cpu" : "cuda";
            std::fprintf(trace.file, "attention %s %.9g %s\n", t->name, scale, backend);
            trace.tensor("query", t->src[0]);
            trace.tensor("key", t->src[1]);
            trace.tensor("value", t->src[2]);
            trace.tensor("mask", t->src[3]);
            trace.tensor("output", t);
            break;
        }
        default:
            check(false, "unexpected prefill operation");
        }
        return true;
    }

public:
    void start(llama_context_params& params, const char* path) {
        if (llama_supports_gpu_offload()) {
            check(mkdir("/probe", 0755) == 0 &&
                      mount("probe", "/probe", "9p", 0, "trans=virtio,version=9p2000.L") == 0,
                  "mount prefill trace");
        }
        file = std::fopen(path, "wb");
        check(file, "open prefill trace");
        std::fputs("AEMU prefill 3\n", file);
        params.cb_eval = evaluate;
        params.cb_eval_user_data = this;
    }

    void prompt(const llama_token* tokens, int count) {
        if (file) {
            static_assert(sizeof(llama_token) == 4);
            std::fprintf(file, "tokens %d\n", count);
            check(std::fwrite(tokens, sizeof(*tokens), count, file) == size_t(count), "write prompt");
        }
    }

    void finish() {
        if (file) {
            std::fputs("end\n", file);
            check(std::fclose(file) == 0, "close prefill trace");
            file = nullptr;
        }
    }
};
